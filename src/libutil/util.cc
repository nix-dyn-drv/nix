#include "nix/util/util.hh"
#include "nix/util/ref.hh"
#include "nix/util/fmt.hh"
#include "nix/util/signals.hh"
#include "nix/util/environment-variables.hh"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstring>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <boost/lexical_cast.hpp>
#include <stdint.h>

#ifdef NDEBUG
#  error "Nix may not be built with assertions disabled (i.e. with -DNDEBUG)."
#endif

namespace nix {

void FormatError::anchor() {}

bad_ref_cast::~bad_ref_cast() {}

void initLibUtil()
{
    // Check that exception handling works. Exception handling has been observed
    // not to work on darwin when the linker flags aren't quite right.
    // In this case we don't want to expose the user to some unrelated uncaught
    // exception, but rather tell them exactly that exception handling is
    // broken.
    // When exception handling fails, the message tends to be printed by the
    // C++ runtime, followed by an abort.
    // For example on macOS we might see an error such as
    // libc++abi: terminating with uncaught exception of type nix::SystemError: error: C++ exception handling is broken.
    // This would appear to be a problem with the way Nix was compiled and/or linked and/or loaded.
    bool caught = false;
    try {
        throwExceptionSelfCheck();
    } catch (const nix::Error & _e) {
        caught = true;
    }
    // This is not actually the main point of this check, but let's make sure anyway:
    assert(caught);

    /* libsodium is NOT initialised here any more. It is initialised on first use in
       signature/local-keys.cc instead, because `sodium_alloc_init`'s page-size probing
       showed up as ~2.4% of a no-op build's wall (100% of the `sysconf` samples) in a
       process that never verifies a signature -- substitution off means there is
       nothing to verify. See `ensureSodiumInitialised`. */
}

//////////////////////////////////////////////////////////////////////

std::vector<char *> stringsToCharPtrs(const Strings & ss)
{
    std::vector<char *> res;
    for (const auto & s : ss)
        res.push_back(const_cast<char *>(requireCString(s)));
    res.push_back(nullptr);
    return res;
}

//////////////////////////////////////////////////////////////////////

std::string chomp(std::string_view s)
{
    size_t i = s.find_last_not_of(" \n\r\t");
    return i == s.npos ? "" : std::string(s, 0, i + 1);
}

std::string trim(std::string_view s, std::string_view whitespace)
{
    auto i = s.find_first_not_of(whitespace);
    if (i == s.npos)
        return "";
    auto j = s.find_last_not_of(whitespace);
    return std::string(s, i, j == s.npos ? j : j - i + 1);
}

std::string replaceStrings(std::string res, std::string_view from, std::string_view to)
{
    if (from.empty())
        return res;
    size_t pos = 0;
    while ((pos = res.find(from, pos)) != res.npos) {
        res.replace(pos, from.size(), to);
        pos += to.size();
    }
    return res;
}

/**
 * Simultaneous single-pass rewrite.
 *
 * The previous implementation was quadratic twice over, and at graph scale both
 * factors grow together:
 *
 *   for (each of N rewrites)          // N full scans of the subject
 *     while (s.find(from, j) ...)
 *       s.replace(j, from.size(), to) // memmoves the ENTIRE tail per match
 *                                     // whenever from.size() != to.size()
 *
 * Resolving a CA derivation rewrites the structured-attrs `__json` blob, which is
 * 0.6-35 MB for a chunked whole-graph build, with one rewrite entry per resolved
 * input. Both N and the blob grow as a build proceeds, so per-derivation cost
 * climbs with the work already done. Measured on whole-graph Chromium dispatch:
 * the late phase ran ~44.5 s per chunk against ~1.3 s early (34x), and a 180 s
 * profile of it attributed 89.6% of the parent's CPU to this one call chain
 * (applyRewrites -> StructuredAttrs::rewrite -> rewriteStrings), split 67.8%
 * memcpy (the tail shifts) / 19.7% memchr+memcmp (the repeated scans).
 *
 * This version walks the subject ONCE and applies whichever rewrite matches at
 * each position, appending into a fresh buffer so nothing is ever shifted:
 * O(|s|) regardless of N, and no per-match tail memmove.
 *
 * Semantics: rewrites are applied SIMULTANEOUSLY, longest key first. That is the
 * natural reading of "replace all occurrences of the keys", and it differs from
 * the old sequential behaviour only when one rewrite's output could itself be
 * matched by another rewrite. Nix's callers cannot hit that: `resolve()` maps
 * fixed 53-byte placeholders ('/' + 52 base32 chars) to store paths, and
 * `make-content-addressed` maps store paths to store paths; in both, the hash
 * part makes keys mutually non-overlapping. Applying simultaneously also removes
 * a latent hang in the old loop, which restarted `find` AT the replacement
 * rather than after it, and so spun forever if a value contained its own key.
 *
 * `matches` positions are offsets in the ORIGINAL subject. The only caller that
 * passes it (RewritingSink) asserts `from.size() == to.size()` for every rewrite,
 * so original and rewritten offsets coincide there and the contract is unchanged.
 *
 * NIX_PROTO_REWRITE_FAST=0 restores the old implementation, so the two can be
 * A/B'd in one binary rather than by swapping libraries.
 */
std::string
rewriteStrings(std::string s, const StringMap & rewrites, std::set<uint64_t> * matches, uint64_t offsetShift)
{
    static const bool fast = getEnv("NIX_PROTO_REWRITE_FAST").value_or("1") != "0";

    if (!fast) {
        for (auto & i : rewrites) {
            if (i.first == i.second)
                continue;
            size_t j = 0;
            while ((j = s.find(i.first, j)) != s.npos) {
                if (matches)
                    matches->insert(j + offsetShift);
                s.replace(j, i.first.size(), i.second);
            }
        }
        return s;
    }

    if (rewrites.empty() || s.empty())
        return s;

    /* Index the rewrites: a lookup table keyed on the candidate's first byte (so
       the scan can skip whole runs), plus the distinct key lengths, longest
       first. Nix's hot case is a set of equal-length placeholders, so `lengths`
       is normally a single entry and the inner loop runs once. */
    std::array<bool, 256> isFirstByte{};
    std::vector<size_t> lengths;
    std::unordered_map<std::string_view, const std::string *> byKey;
    unsigned char soleFirstByte = 0;
    size_t distinctFirstBytes = 0;

    for (auto & [from, to] : rewrites) {
        if (from.empty() || from == to)
            continue;
        byKey.emplace(std::string_view{from}, &to);
        auto fb = static_cast<unsigned char>(from[0]);
        if (!isFirstByte[fb]) {
            isFirstByte[fb] = true;
            soleFirstByte = fb;
            ++distinctFirstBytes;
        }
        if (std::find(lengths.begin(), lengths.end(), from.size()) == lengths.end())
            lengths.push_back(from.size());
    }
    if (byKey.empty())
        return s;
    std::sort(lengths.begin(), lengths.end(), std::greater<size_t>());

    const char * data = s.data();
    const size_t n = s.size();
    std::string out;
    bool any = false;
    size_t i = 0, copied = 0;

    while (i < n) {
        /* Skip to the next byte that could begin a key. With a single distinct
           first byte -- the usual case, '/' -- this is one memchr over the gap
           rather than a byte-at-a-time loop. */
        if (distinctFirstBytes == 1) {
            auto p = static_cast<const char *>(memchr(data + i, soleFirstByte, n - i));
            if (!p)
                break;
            i = static_cast<size_t>(p - data);
        } else if (!isFirstByte[static_cast<unsigned char>(data[i])]) {
            ++i;
            continue;
        }

        bool hit = false;
        for (size_t len : lengths) {
            if (i + len > n)
                continue;
            auto it = byKey.find(std::string_view{data + i, len});
            if (it == byKey.end())
                continue;
            if (!any) {
                /* Allocate lazily: a subject with no match at all is returned
                   untouched rather than copied, which is the common case for
                   most env values and every plain string that names no input. */
                out.reserve(n + n / 8);
                any = true;
            }
            out.append(data + copied, i - copied);
            if (matches)
                matches->insert(i + offsetShift);
            out.append(*it->second);
            i += len;
            copied = i;
            hit = true;
            break;
        }
        if (!hit)
            ++i;
    }

    if (!any)
        return s;
    out.append(data + copied, n - copied);
    return out;
}

template<class N>
std::optional<N> string2Int(const std::string_view s)
{
    if (s.substr(0, 1) == "-" && !std::numeric_limits<N>::is_signed)
        return std::nullopt;
    try {
        return boost::lexical_cast<N>(s.data(), s.size());
    } catch (const boost::bad_lexical_cast &) {
        return std::nullopt;
    }
}

// Explicitly instantiated in one place for faster compilation
template std::optional<unsigned char> string2Int<unsigned char>(const std::string_view s);
template std::optional<unsigned short> string2Int<unsigned short>(const std::string_view s);
template std::optional<unsigned int> string2Int<unsigned int>(const std::string_view s);
template std::optional<unsigned long> string2Int<unsigned long>(const std::string_view s);
template std::optional<unsigned long long> string2Int<unsigned long long>(const std::string_view s);
template std::optional<signed char> string2Int<signed char>(const std::string_view s);
template std::optional<signed short> string2Int<signed short>(const std::string_view s);
template std::optional<signed int> string2Int<signed int>(const std::string_view s);
template std::optional<signed long> string2Int<signed long>(const std::string_view s);
template std::optional<signed long long> string2Int<signed long long>(const std::string_view s);

template<class N>
std::optional<N> string2Float(const std::string_view s)
{
    try {
        return boost::lexical_cast<N>(s.data(), s.size());
    } catch (const boost::bad_lexical_cast &) {
        return std::nullopt;
    }
}

template std::optional<double> string2Float<double>(const std::string_view s);
template std::optional<float> string2Float<float>(const std::string_view s);

static const int64_t conversionNumber = 1024;

SizeUnit getSizeUnit(int64_t value)
{
    auto unit = sizeUnits.begin();
    uint64_t absValue = std::abs(value);
    while (absValue > conversionNumber && unit < sizeUnits.end()) {
        unit++;
        absValue /= conversionNumber;
    }
    return *unit;
}

std::optional<SizeUnit> getCommonSizeUnit(std::initializer_list<int64_t> values)
{
    assert(values.size() > 0);

    auto it = values.begin();
    SizeUnit unit = getSizeUnit(*it);
    it++;

    for (; it != values.end(); it++) {
        if (unit != getSizeUnit(*it)) {
            return std::nullopt;
        }
    }

    return unit;
}

std::string renderSizeWithoutUnit(int64_t value, SizeUnit unit, bool align)
{
    // bytes should also displayed as KiB => 100 Bytes => 0.1 KiB
    auto power = std::max<std::underlying_type_t<SizeUnit>>(1, std::to_underlying(unit));
    double denominator = std::pow(conversionNumber, power);
    double result = (double) value / denominator;
    return fmt(align ? "%6.1f" : "%.1f", result);
}

char getSizeUnitSuffix(SizeUnit unit)
{
    switch (unit) {
#define NIX_UTIL_DEFINE_SIZE_UNIT(name, suffix) \
    case SizeUnit::name:                        \
        return suffix;
        NIX_UTIL_SIZE_UNITS
#undef NIX_UTIL_DEFINE_SIZE_UNIT
    }

    assert(false);
}

std::string renderSize(int64_t value, bool align)
{
    SizeUnit unit = getSizeUnit(value);
    return fmt("%s %ciB", renderSizeWithoutUnit(value, unit, align), getSizeUnitSuffix(unit));
}

bool hasPrefix(std::string_view s, std::string_view prefix)
{
    return s.compare(0, prefix.size(), prefix) == 0;
}

bool hasSuffix(std::string_view s, std::string_view suffix)
{
    return s.size() >= suffix.size() && s.substr(s.size() - suffix.size()) == suffix;
}

std::string toLower(std::string s)
{
    for (auto & c : s)
        c = std::tolower(c);
    return s;
}

std::string escapeShellArgAlways(const std::string_view s)
{
    std::string r;
    r.reserve(s.size() + 2);
    r += '\'';
    for (auto & i : s)
        if (i == '\'')
            r += "'\\''";
        else
            r += i;
    r += '\'';
    return r;
}

void ignoreExceptionInDestructor(Verbosity lvl)
{
    /* Make sure no exceptions leave this function.
       printError() also throws when remote is closed. */
    try {
        try {
            throw;
        } catch (Error & e) {
            printMsg(lvl, ANSI_RED "error (ignored):" ANSI_NORMAL " %s", e.info().msg);
        } catch (std::exception & e) {
            printMsg(lvl, ANSI_RED "error (ignored):" ANSI_NORMAL " %s", e.what());
        }
    } catch (...) {
    }
}

void ignoreExceptionExceptInterrupt(Verbosity lvl)
{
    try {
        throw;
    } catch (const Interrupted & e) {
        throw;
    } catch (const Cancelled & e) {
        /* Morally the same as Interrupted, just not triggered by a user but some other
           cancellation. */
        throw;
    } catch (Error & e) {
        printMsg(lvl, ANSI_RED "error (ignored):" ANSI_NORMAL " %s", e.info().msg);
    } catch (std::exception & e) {
        printMsg(lvl, ANSI_RED "error (ignored):" ANSI_NORMAL " %s", e.what());
    }
}

std::string stripIndentation(std::string_view s)
{
    size_t minIndent = 10000;
    size_t curIndent = 0;
    bool atStartOfLine = true;

    for (auto & c : s) {
        if (atStartOfLine && c == ' ')
            curIndent++;
        else if (c == '\n') {
            if (atStartOfLine)
                minIndent = std::max(minIndent, curIndent);
            curIndent = 0;
            atStartOfLine = true;
        } else {
            if (atStartOfLine) {
                minIndent = std::min(minIndent, curIndent);
                atStartOfLine = false;
            }
        }
    }

    std::string res;

    size_t pos = 0;
    while (pos < s.size()) {
        auto eol = s.find('\n', pos);
        if (eol == s.npos)
            eol = s.size();
        if (eol - pos > minIndent)
            res.append(s.substr(pos + minIndent, eol - pos - minIndent));
        res.push_back('\n');
        pos = eol + 1;
    }

    return res;
}

std::pair<std::string_view, std::string_view> getLine(std::string_view s)
{
    auto newline = s.find('\n');

    if (newline == s.npos) {
        return {s, ""};
    } else {
        auto line = s.substr(0, newline);
        if (!line.empty() && line[line.size() - 1] == '\r')
            line = line.substr(0, line.size() - 1);
        return {line, s.substr(newline + 1)};
    }
}

} // namespace nix
