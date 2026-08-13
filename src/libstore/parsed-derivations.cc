#include "nix/store/parsed-derivations.hh"
#include "nix/util/environment-variables.hh"
#include "nix/store/store-api.hh"
#include "nix/store/derivations.hh"
#include "nix/store/derivation/elaborate.hh"

#include <nlohmann/json.hpp>
#include <regex>

namespace nix {

/* Defer building the `__json` DOM until something reads it.
 *
 * `NIX_PROTO_SAX=0` restores the eager parse, kept as an A/B switch while this is
 * measured; there is no correctness difference, only WHEN the parse happens (and
 * therefore when a malformed `__json` is reported).
 *
 * Earlier iterations of this used a substring scan over the raw bytes to decide
 * whether skipping was safe, because callers read the DOM field directly. That
 * scan then cost ~49% of the run it was meant to speed up — 25 `find()` passes
 * per blob, every one a full scan on the common miss. Making the DOM private and
 * lazy removes the need to guess: nothing can observe an unbuilt DOM, so no hint
 * is required and no bytes are scanned. */
static bool lazyStructuredAttrs()
{
    static const bool e = getEnv("NIX_PROTO_SAX").value_or("1") != "0";
    return e;
}

/* `NIX_PROTO_SAX=2`: additionally answer top-level probes (`atTopLevel`) with a
   raw-bytes scan instead of materializing the DOM. See the header comment. */
static bool probeStructuredAttrs()
{
    static const bool e = getEnv("NIX_PROTO_SAX").value_or("") == "2";
    return e;
}

/* Skip one JSON value starting at `i` (its first non-whitespace byte); return
   the index one past its end, or nullopt on anything irregular. String/escape-
   aware; tracks {}/[] depth; scalars run to the next delimiter. Structural
   only — the matched slice is always handed to `nlohmann::json::parse`, so
   value-level correctness never rests on this scan; a mis-skip surfaces as a
   parse failure or an index inconsistency, both of which fall back to `dom()`.

   Why hand-rolled rather than nlohmann SAX (measured, 2026-08-13): the winning
   access pattern is ONE scan indexing every top-level key by byte range, with
   per-probe slice parses. nlohmann's SAX interface exposes no byte offsets, so
   its one-shot capture must either rescan per probe — measured at +14% on the
   hermetic llc no-op (~14 probes x 1,775 drvs = ~1.1 GB rescanned), the exact
   repeated-scan trap the file header records — or DOM-build every value, which
   is `dom()` again. */
static std::optional<size_t> skipJsonValue(std::string_view s, size_t i)
{
    auto skipString = [&](size_t j) -> std::optional<size_t> {
        /* j points at the opening quote. */
        for (++j; j < s.size(); ++j) {
            if (s[j] == '\\') {
                ++j; /* skip the escaped byte; \uXXXX's remaining bytes are plain */
            } else if (s[j] == '"')
                return j + 1;
        }
        return std::nullopt;
    };
    if (i >= s.size())
        return std::nullopt;
    char c = s[i];
    if (c == '"')
        return skipString(i);
    if (c == '{' || c == '[') {
        size_t depth = 0;
        for (size_t j = i; j < s.size(); ++j) {
            char d = s[j];
            if (d == '"') {
                auto e = skipString(j);
                if (!e)
                    return std::nullopt;
                j = *e - 1;
            } else if (d == '{' || d == '[')
                ++depth;
            else if (d == '}' || d == ']') {
                if (depth == 0)
                    return std::nullopt;
                if (--depth == 0)
                    return j + 1;
            }
        }
        return std::nullopt;
    }
    /* number / true / false / null: run to the next delimiter. */
    size_t j = i;
    while (j < s.size() && s[j] != ',' && s[j] != '}' && s[j] != ']' && !strchr(" \t\n\r", s[j]))
        ++j;
    return j > i ? std::optional(j) : std::nullopt;
}

std::optional<nlohmann::json> StructuredAttrs::atTopLevel(std::string_view name) const
{
    auto viaDom = [&]() -> std::optional<nlohmann::json> {
        auto & d = dom();
        auto it = d.find(name);
        if (it == d.end())
            return std::nullopt;
        return it->second;
    };
    if (materialized || !rawEncoded || !probeStructuredAttrs() || topIndexBad)
        return viaDom();

    if (!topIndex) {
        /* One structural pass over the raw bytes, indexing every top-level
           key. Keys containing an escape are stored raw and simply never
           match a probe (probed names are plain ASCII identifiers); if such a
           key were probed the miss falls through to the absent case, which is
           wrong — so any escaped KEY marks the whole index bad instead. */
        std::map<std::string, std::pair<size_t, size_t>, std::less<>> idx;
        std::string_view s = *rawEncoded;
        auto ws = [&](size_t i) {
            while (i < s.size() && strchr(" \t\n\r", s[i]))
                ++i;
            return i;
        };
        bool bad = false;
        size_t i = ws(0);
        if (i >= s.size() || s[i] != '{')
            bad = true;
        else {
            i = ws(i + 1);
            if (i < s.size() && s[i] == '}')
                ; /* empty object: valid, empty index */
            else
                while (true) {
                    if (i >= s.size() || s[i] != '"') {
                        bad = true;
                        break;
                    }
                    size_t keyStart = i + 1, k = keyStart;
                    while (k < s.size() && s[k] != '"') {
                        if (s[k] == '\\') {
                            bad = true;
                            break;
                        }
                        ++k;
                    }
                    if (bad || k >= s.size()) {
                        bad = true;
                        break;
                    }
                    std::string key{s.substr(keyStart, k - keyStart)};
                    i = ws(k + 1);
                    if (i >= s.size() || s[i] != ':') {
                        bad = true;
                        break;
                    }
                    i = ws(i + 1);
                    auto end = skipJsonValue(s, i);
                    if (!end) {
                        bad = true;
                        break;
                    }
                    idx.emplace(std::move(key), std::pair{i, *end});
                    i = ws(*end);
                    if (i < s.size() && s[i] == ',') {
                        i = ws(i + 1);
                        continue;
                    }
                    if (i < s.size() && s[i] == '}')
                        break;
                    bad = true;
                    break;
                }
        }
        if (bad) {
            topIndexBad = true;
            return viaDom();
        }
        topIndex = std::move(idx);
    }

    auto it = topIndex->find(name);
    if (it == topIndex->end())
        return std::nullopt; /* clean index, key absent: definitive */
    auto [start, end] = it->second;
    try {
        return nlohmann::json::parse(std::string_view(*rawEncoded).substr(start, end - start));
    } catch (...) {
        /* A slice that does not parse means the index mis-skipped: distrust
           it entirely from now on. */
        topIndexBad = true;
        return viaDom();
    }
}

StructuredAttrs StructuredAttrs::parse(std::string_view encoded)
{
    try {
        StructuredAttrs r;
        if (lazyStructuredAttrs()) {
            r.rawEncoded = std::string(encoded);
            r.materialized = false;
        } else {
            r.domCache = nlohmann::json::parse(encoded);
            r.materialized = true;
        }
        return r;
    } catch (std::exception & e) {
        throw Error("cannot process %s attribute: %s", envVarName, e.what());
    }
}

StructuredAttrs StructuredAttrs::parse(std::string && encoded)
{
    try {
        StructuredAttrs r;
        if (lazyStructuredAttrs()) {
            /* The point of the overload: keep the caller's buffer instead of
               copying a blob that can be megabytes on a generated per-edge
               derivation. */
            r.rawEncoded = std::move(encoded);
            r.materialized = false;
        } else {
            r.domCache = nlohmann::json::parse(encoded);
            r.materialized = true;
        }
        return r;
    } catch (std::exception & e) {
        throw Error("cannot process %s attribute: %s", envVarName, e.what());
    }
}

void StructuredAttrs::rewrite(const StringMap & rewrites)
{
    /* The whole point of keeping the bytes: a rewrite is string substitution, so
       whenever the bytes are still around there is nothing to dump and nothing to
       re-parse. This is the `derivations.cc` "rewrite the JSON AST properly,
       rather than dump parse round trip" TODO, answered by not having to use the
       AST.

       The test is `rawEncoded`, NOT `!materialized`. Per the invariant on that
       member, the bytes are dropped as soon as the DOM is MUTATED, so their mere
       presence already means they faithfully encode the current value — a
       read-only `dom()` materializes the cache but deliberately keeps them. That
       distinction is the whole ballgame here: `DerivationOptions` reads the DOM
       through eight read-only `dom()` calls before a derivation is resolved, so
       under the old `!materialized` test every subsequent rewrite dumped and
       re-parsed a multi-MB blob whose correct bytes were sitting right there.
       Measured in the Chromium dispatch tail: nlohmann serializer+lexer frames
       were 2.11% of parent CPU, against a rewrite chain that this same series of
       fixes has since cut by ~5.6x — so that share was about to become the
       visible one.

       The DOM, if a read built one, is stale once the bytes change: drop it and
       let the next reader rebuild lazily from the rewritten bytes. Callers cannot
       hold a `dom()` reference across this call, but that was already true — the
       round-trip below reassigns `domCache` outright. */
    if (rawEncoded) {
        rawEncoded = rewriteStrings(std::move(*rawEncoded), rewrites);
        materialized = false;
        domCache.clear();
        return;
    }
    /* Reached only when the DOM was MUTATED and the bytes are therefore gone
       (e.g. `prepareStructuredAttrs`). Genuinely needs the round-trip. */
    auto jsonS = static_cast<nlohmann::json>(domCache).dump();
    jsonS = rewriteStrings(std::move(jsonS), rewrites);
    domCache = nlohmann::json::parse(jsonS);
    materialized = true;
    rawEncoded.reset();
}

std::optional<StructuredAttrs> StructuredAttrs::tryExtract(StringPairs & env)
{
    /* Parse the __json attribute, if any. */
    auto jsonAttr = env.find(envVarName);
    if (jsonAttr != env.end()) {
        auto encoded = std::move(jsonAttr->second);
        env.erase(jsonAttr);
        /* std::move: these bytes are ours already, and copying them here was one
           full blob copy per derivation read. */
        return parse(std::move(encoded));
    } else
        return {};
}

std::pair<std::string_view, std::string> StructuredAttrs::unparse() const
{
    /* If we still hold the bytes, they ARE the value — returning them skips a
       serialization. `dom()` is deliberately not called here.

       Testing `rawEncoded` rather than `!materialized` for the same reason as in
       `rewrite()` above: the bytes are dropped when the DOM is MUTATED, so their
       presence alone means they are current. A read-only `dom()` leaves them
       intact, and under the old test that read cost every later `unparse()` a
       full re-serialization of a blob it already had verbatim. */
    if (rawEncoded)
        return {envVarName, *rawEncoded};
    // TODO don't copy the JSON object just to dump it.
    return {envVarName, static_cast<nlohmann::json>(domCache).dump()};
}

void StructuredAttrs::checkKeyNotInUse(const StringPairs & env)
{
    if (env.count(envVarName))
        throw Error(
            "Cannot have an environment variable named '__json'. This key is reserved for encoding structured attrs");
}

static std::regex shVarName("[A-Za-z_][A-Za-z0-9_]*");

/**
 * Write a JSON representation of store object metadata, such as the
 * hash and the references.
 *
 * @note Do *not* use `ValidPathInfo::toJSON` because this function is
 * subject to stronger stability requirements since it is used to
 * prepare build environments. Perhaps someday we'll have a versionining
 * mechanism to allow this to evolve again and get back in sync, but for
 * now we must not change - not even extend - the behavior.
 */
static nlohmann::json pathInfoToJSON(Store & store, const StorePathSet & storePaths)
{
    using nlohmann::json;

    nlohmann::json::array_t jsonList = json::array();

    for (auto & storePath : storePaths) {
        auto info = store.queryPathInfo(storePath);

        auto & jsonPath = jsonList.emplace_back(json::object());

        jsonPath["narHash"] = info->narHash.to_string(HashFormat::Nix32, true);
        jsonPath["narSize"] = info->narSize;

        {
            auto & jsonRefs = jsonPath["references"] = json::array();
            for (auto & ref : info->references)
                jsonRefs.emplace_back(store.printStorePath(ref));
        }

        if (info->ca)
            jsonPath["ca"] = renderContentAddress(info->ca);

        // Add the path to the object whose metadata we are including.
        jsonPath["path"] = store.printStorePath(storePath);

        jsonPath["valid"] = true;

        jsonPath["closureSize"] = ({
            uint64_t totalNarSize = 0;
            StorePathSet closure;
            store.computeFSClosure(info->path, closure, false, false);
            for (auto & p : closure) {
                auto info = store.queryPathInfo(p);
                totalNarSize += info->narSize;
            }
            totalNarSize;
        });
    }
    return jsonList;
}

nlohmann::json::object_t StructuredAttrs::prepareStructuredAttrs(
    Store & store, const BasicDerivation & drv, const StorePathSet & inputPaths, const StringSet & outputNames) const
{
    /* Copy to then modify */
    auto json = dom(); /* materializes: the builder must get the real attrs */

    /* Add an "outputs" object containing the output paths. */
    nlohmann::json outputsJson;
    for (auto & outputName : outputNames)
        outputsJson[outputName] = hashPlaceholder(outputName);
    json["outputs"] = std::move(outputsJson);

    /* Handle exportReferencesGraph. */
    for (auto & [key, storePaths] : drv.options.exportReferencesGraph) {
        json[key] = pathInfoToJSON(store, store.exportReferences(storePaths, inputPaths));
    }

    return json;
}

std::string StructuredAttrs::writeShell(const nlohmann::json::object_t & json)
{

    auto handleSimpleType = [](const nlohmann::json & value) -> std::optional<std::string> {
        if (value.is_string())
            return escapeShellArgAlways(value.get<std::string_view>());

        if (value.is_number()) {
            auto f = value.get<float>();
            if (std::ceil(f) == f)
                return std::to_string(value.get<int>());
        }

        if (value.is_null())
            return std::string("''");

        if (value.is_boolean())
            return value.get<bool>() ? std::string("1") : std::string("");

        return {};
    };

    std::string jsonSh;

    for (auto & [key, value] : json) {

        if (!std::regex_match(key, shVarName))
            continue;

        auto s = handleSimpleType(value);
        if (s)
            jsonSh += fmt("declare %s=%s\n", key, *s);

        else if (value.is_array()) {
            std::string s2;
            bool good = true;

            for (auto & value2 : value) {
                auto s3 = handleSimpleType(value2);
                if (!s3) {
                    good = false;
                    break;
                }
                s2 += *s3;
                s2 += ' ';
            }

            if (good)
                jsonSh += fmt("declare -a %s=(%s)\n", key, s2);
        }

        else if (value.is_object()) {
            std::string s2;
            bool good = true;

            for (auto & [key2, value2] : value.items()) {
                auto s3 = handleSimpleType(value2);
                if (!s3) {
                    good = false;
                    break;
                }
                s2 += fmt("[%s]=%s ", escapeShellArgAlways(key2), *s3);
            }

            if (good)
                jsonSh += fmt("declare -A %s=(%s)\n", key, s2);
        }
    }

    return jsonSh;
}

} // namespace nix
