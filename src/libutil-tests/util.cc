#include "nix/util/util.hh"
#include "nix/util/types.hh"
#include "nix/util/tests/gmock-matchers.hh"

#include <limits.h>
#include <gtest/gtest.h>
#include <gmock/gmock.h>

#include <string>
#include <string_view>

namespace nix {

/* ----------- tests for util.hh --------------------------------------------*/

/* ----------------------------------------------------------------------------
 * hasPrefix
 * --------------------------------------------------------------------------*/

TEST(hasPrefix, emptyStringHasNoPrefix)
{
    ASSERT_FALSE(hasPrefix("", "foo"));
}

TEST(hasPrefix, emptyStringIsAlwaysPrefix)
{
    ASSERT_TRUE(hasPrefix("foo", ""));
    ASSERT_TRUE(hasPrefix("jshjkfhsadf", ""));
}

TEST(hasPrefix, trivialCase)
{
    ASSERT_TRUE(hasPrefix("foobar", "foo"));
}

/* ----------------------------------------------------------------------------
 * hasSuffix
 * --------------------------------------------------------------------------*/

TEST(hasSuffix, emptyStringHasNoSuffix)
{
    ASSERT_FALSE(hasSuffix("", "foo"));
}

TEST(hasSuffix, trivialCase)
{
    ASSERT_TRUE(hasSuffix("foo", "foo"));
    ASSERT_TRUE(hasSuffix("foobar", "bar"));
}

/* ----------------------------------------------------------------------------
 * getLine
 * --------------------------------------------------------------------------*/

TEST(getLine, all)
{
    {
        auto [line, rest] = getLine("foo\nbar\nxyzzy");
        ASSERT_EQ(line, "foo");
        ASSERT_EQ(rest, "bar\nxyzzy");
    }

    {
        auto [line, rest] = getLine("foo\r\nbar\r\nxyzzy");
        ASSERT_EQ(line, "foo");
        ASSERT_EQ(rest, "bar\r\nxyzzy");
    }

    {
        auto [line, rest] = getLine("foo\n");
        ASSERT_EQ(line, "foo");
        ASSERT_EQ(rest, "");
    }

    {
        auto [line, rest] = getLine("foo");
        ASSERT_EQ(line, "foo");
        ASSERT_EQ(rest, "");
    }

    {
        auto [line, rest] = getLine("");
        ASSERT_EQ(line, "");
        ASSERT_EQ(rest, "");
    }
}

/* ----------------------------------------------------------------------------
 * toLower
 * --------------------------------------------------------------------------*/

TEST(toLower, emptyString)
{
    ASSERT_EQ(toLower(""), "");
}

TEST(toLower, nonLetters)
{
    auto s = "!@(*$#)(@#=\\234_";
    ASSERT_EQ(toLower(s), s);
}

// std::tolower() doesn't handle unicode characters. In the context of
// store paths this isn't relevant but doesn't hurt to record this behavior
// here.
TEST(toLower, umlauts)
{
    auto s = "ÄÖÜ";
    ASSERT_EQ(toLower(s), "ÄÖÜ");
}

/* ----------------------------------------------------------------------------
 * string2Float
 * --------------------------------------------------------------------------*/

TEST(string2Float, emptyString)
{
    ASSERT_EQ(string2Float<double>(""), std::nullopt);
}

TEST(string2Float, trivialConversions)
{
    ASSERT_EQ(string2Float<double>("1.0"), 1.0);

    ASSERT_EQ(string2Float<double>("0.0"), 0.0);

    ASSERT_EQ(string2Float<double>("-100.25"), -100.25);
}

/* ----------------------------------------------------------------------------
 * string2Int
 * --------------------------------------------------------------------------*/

TEST(string2Int, emptyString)
{
    ASSERT_EQ(string2Int<int>(""), std::nullopt);
}

TEST(string2Int, trivialConversions)
{
    ASSERT_EQ(string2Int<int>("1"), 1);

    ASSERT_EQ(string2Int<int>("0"), 0);

    ASSERT_EQ(string2Int<int>("-100"), -100);
}

/* ----------------------------------------------------------------------------
 * getSizeUnit
 * --------------------------------------------------------------------------*/

TEST(getSizeUnit, misc)
{
    ASSERT_EQ(getSizeUnit(0), SizeUnit::Base);
    ASSERT_EQ(getSizeUnit(100), SizeUnit::Base);
    ASSERT_EQ(getSizeUnit(100), SizeUnit::Base);
    ASSERT_EQ(getSizeUnit(972), SizeUnit::Base);
    ASSERT_EQ(getSizeUnit(973), SizeUnit::Base); // FIXME: should round down
    ASSERT_EQ(getSizeUnit(1024), SizeUnit::Base);
    ASSERT_EQ(getSizeUnit(-1024), SizeUnit::Base);
    ASSERT_EQ(getSizeUnit(1024 * 1024), SizeUnit::Kilo);
    ASSERT_EQ(getSizeUnit(1100 * 1024), SizeUnit::Mega);
    ASSERT_EQ(getSizeUnit(2ULL * 1024 * 1024 * 1024), SizeUnit::Giga);
    ASSERT_EQ(getSizeUnit(2100ULL * 1024 * 1024 * 1024), SizeUnit::Tera);
}

/* ----------------------------------------------------------------------------
 * getCommonSizeUnit
 * --------------------------------------------------------------------------*/

TEST(getCommonSizeUnit, misc)
{
    ASSERT_EQ(getCommonSizeUnit({0}), SizeUnit::Base);
    ASSERT_EQ(getCommonSizeUnit({0, 100}), SizeUnit::Base);
    ASSERT_EQ(getCommonSizeUnit({100, 0}), SizeUnit::Base);
    ASSERT_EQ(getCommonSizeUnit({100, 1024 * 1024}), std::nullopt);
    ASSERT_EQ(getCommonSizeUnit({1024 * 1024, 100}), std::nullopt);
    ASSERT_EQ(getCommonSizeUnit({1024 * 1024, 1024 * 1024}), SizeUnit::Kilo);
    ASSERT_EQ(getCommonSizeUnit({2100ULL * 1024 * 1024 * 1024, 2100ULL * 1024 * 1024 * 1024}), SizeUnit::Tera);
}

/* ----------------------------------------------------------------------------
 * renderSizeWithoutUnit
 * --------------------------------------------------------------------------*/

TEST(renderSizeWithoutUnit, misc)
{
    ASSERT_EQ(renderSizeWithoutUnit(0, SizeUnit::Base, true), "   0.0");
    ASSERT_EQ(renderSizeWithoutUnit(100, SizeUnit::Base, true), "   0.1");
    ASSERT_EQ(renderSizeWithoutUnit(100, SizeUnit::Base), "0.1");
    ASSERT_EQ(renderSizeWithoutUnit(972, SizeUnit::Base, true), "   0.9");
    ASSERT_EQ(renderSizeWithoutUnit(973, SizeUnit::Base, true), "   1.0"); // FIXME: should round down
    ASSERT_EQ(renderSizeWithoutUnit(1024, SizeUnit::Base, true), "   1.0");
    ASSERT_EQ(renderSizeWithoutUnit(-1024, SizeUnit::Base, true), "  -1.0");
    ASSERT_EQ(renderSizeWithoutUnit(1024 * 1024, SizeUnit::Kilo, true), "1024.0");
    ASSERT_EQ(renderSizeWithoutUnit(1100 * 1024, SizeUnit::Mega, true), "   1.1");
    ASSERT_EQ(renderSizeWithoutUnit(2ULL * 1024 * 1024 * 1024, SizeUnit::Giga, true), "   2.0");
    ASSERT_EQ(renderSizeWithoutUnit(2100ULL * 1024 * 1024 * 1024, SizeUnit::Tera, true), "   2.1");
}

/* ----------------------------------------------------------------------------
 * renderSize
 * --------------------------------------------------------------------------*/

TEST(renderSize, misc)
{
    ASSERT_EQ(renderSize(0, true), "   0.0 KiB");
    ASSERT_EQ(renderSize(100, true), "   0.1 KiB");
    ASSERT_EQ(renderSize(100), "0.1 KiB");
    ASSERT_EQ(renderSize(972, true), "   0.9 KiB");
    ASSERT_EQ(renderSize(973, true), "   1.0 KiB"); // FIXME: should round down
    ASSERT_EQ(renderSize(1024, true), "   1.0 KiB");
    ASSERT_EQ(renderSize(-1024, true), "  -1.0 KiB");
    ASSERT_EQ(renderSize(1024 * 1024, true), "1024.0 KiB");
    ASSERT_EQ(renderSize(1100 * 1024, true), "   1.1 MiB");
    ASSERT_EQ(renderSize(2ULL * 1024 * 1024 * 1024, true), "   2.0 GiB");
    ASSERT_EQ(renderSize(2100ULL * 1024 * 1024 * 1024, true), "   2.1 TiB");
}

/* ----------------------------------------------------------------------------
 * rewriteStrings
 * --------------------------------------------------------------------------*/

TEST(rewriteStrings, emptyString)
{
    StringMap rewrites;
    rewrites["this"] = "that";

    ASSERT_EQ(rewriteStrings("", rewrites), "");
}

TEST(rewriteStrings, emptyRewrites)
{
    StringMap rewrites;

    ASSERT_EQ(rewriteStrings("this and that", rewrites), "this and that");
}

TEST(rewriteStrings, successfulRewrite)
{
    StringMap rewrites;
    rewrites["this"] = "that";

    ASSERT_EQ(rewriteStrings("this and that", rewrites), "that and that");
}

TEST(rewriteStrings, doesntOccur)
{
    StringMap rewrites;
    rewrites["foo"] = "bar";

    ASSERT_EQ(rewriteStrings("this and that", rewrites), "this and that");
}

/* The single-pass rewrite must agree with the old sequential one everywhere Nix
   actually uses it. These pin the behaviours a one-pass rewrite could plausibly
   get wrong. */

TEST(rewriteStrings, multipleKeysAppliedInOnePass)
{
    StringMap rewrites;
    rewrites["aaa"] = "1";
    rewrites["bbb"] = "22";
    rewrites["ccc"] = "333";

    ASSERT_EQ(rewriteStrings("aaa bbb ccc aaa", rewrites), "1 22 333 1");
}

/* Replacements both longer and shorter than their key, so any bookkeeping error
   in the copied-so-far offset shows up as a misplaced segment. */
TEST(rewriteStrings, growingAndShrinkingReplacements)
{
    StringMap rewrites;
    rewrites["short"] = "muuuuuuch longer";
    rewrites["a very long key"] = "x";

    ASSERT_EQ(rewriteStrings("[short]{a very long key}short", rewrites), "[muuuuuuch longer]{x}muuuuuuch longer");
}

/* Longest key wins when two keys match at the same position. The old code's
   answer depended on std::map iteration order; this pins the deterministic rule. */
TEST(rewriteStrings, longestKeyWinsAtSamePosition)
{
    StringMap rewrites;
    rewrites["/abc"] = "SHORT";
    rewrites["/abcdef"] = "LONG";

    ASSERT_EQ(rewriteStrings("/abcdef", rewrites), "LONG");
    ASSERT_EQ(rewriteStrings("/abcXY", rewrites), "SHORTXY");
}

/* A value containing its own key hung the old implementation, which restarted
   `find` AT the replacement rather than after it. Simultaneous application
   terminates and rewrites each occurrence exactly once. */
TEST(rewriteStrings, valueContainingItsOwnKeyTerminates)
{
    StringMap rewrites;
    rewrites["/nix"] = "/nix/store/nix";

    ASSERT_EQ(rewriteStrings("/nix and /nix", rewrites), "/nix/store/nix and /nix/store/nix");
}

TEST(rewriteStrings, adjacentAndBoundaryMatches)
{
    StringMap rewrites;
    rewrites["ab"] = "X";

    ASSERT_EQ(rewriteStrings("abab", rewrites), "XX");
    ASSERT_EQ(rewriteStrings("ab", rewrites), "X");
    ASSERT_EQ(rewriteStrings("zab", rewrites), "zX");
    ASSERT_EQ(rewriteStrings("abz", rewrites), "Xz");
    /* A trailing partial key must not read past the end. */
    ASSERT_EQ(rewriteStrings("za", rewrites), "za");
}

TEST(rewriteStrings, identityRewriteIsSkipped)
{
    StringMap rewrites;
    rewrites["same"] = "same";
    rewrites["x"] = "y";

    ASSERT_EQ(rewriteStrings("same x", rewrites), "same y");
}

/* RewritingSink is the only caller passing `matches`, and it asserts every
   rewrite is length-preserving; under that constraint the reported offsets are
   identical in the original and the rewritten string. */
TEST(rewriteStrings, matchOffsetsWithEqualLengths)
{
    StringMap rewrites;
    rewrites["abcd"] = "WXYZ";
    std::set<uint64_t> matches;

    ASSERT_EQ(rewriteStrings("--abcd--abcd", rewrites, &matches), "--WXYZ--WXYZ");
    ASSERT_EQ(matches, (std::set<uint64_t>{2, 8}));
}

TEST(rewriteStrings, matchOffsetsHonourOffsetShift)
{
    StringMap rewrites;
    rewrites["abcd"] = "WXYZ";
    std::set<uint64_t> matches;

    ASSERT_EQ(rewriteStrings("--abcd", rewrites, &matches, 1000), "--WXYZ");
    ASSERT_EQ(matches, (std::set<uint64_t>{1002}));
}

/* The shape Nix actually rewrites: fixed-length placeholders ('/' + 52 base32
   chars) mapping to longer, variable-length store paths, several per subject. */
TEST(rewriteStrings, placeholderToStorePathShape)
{
    StringMap rewrites;
    std::string p1 = "/" + std::string(52, 'a');
    std::string p2 = "/" + std::string(52, 'b');
    rewrites[p1] = "/nix/store/" + std::string(32, '0') + "-foo";
    rewrites[p2] = "/nix/store/" + std::string(32, '1') + "-bar-longer-name";

    auto subject = "{\"a\":\"" + p1 + "\",\"b\":\"" + p2 + "\",\"c\":\"" + p1 + "\"}";
    auto expect = "{\"a\":\"" + rewrites[p1] + "\",\"b\":\"" + rewrites[p2] + "\",\"c\":\"" + rewrites[p1] + "\"}";

    ASSERT_EQ(rewriteStrings(subject, rewrites), expect);
}

/* ----------------------------------------------------------------------------
 * replaceStrings
 * --------------------------------------------------------------------------*/

TEST(replaceStrings, emptyString)
{
    ASSERT_EQ(replaceStrings("", "this", "that"), "");
    ASSERT_EQ(replaceStrings("this and that", "", ""), "this and that");
}

TEST(replaceStrings, successfulReplace)
{
    ASSERT_EQ(replaceStrings("this and that", "this", "that"), "that and that");
}

TEST(replaceStrings, doesntOccur)
{
    ASSERT_EQ(replaceStrings("this and that", "foo", "bar"), "this and that");
}

/* ----------------------------------------------------------------------------
 * trim
 * --------------------------------------------------------------------------*/

TEST(trim, emptyString)
{
    ASSERT_EQ(trim(""), "");
}

TEST(trim, removesWhitespace)
{
    ASSERT_EQ(trim("foo"), "foo");
    ASSERT_EQ(trim("     foo "), "foo");
    ASSERT_EQ(trim("     foo bar baz"), "foo bar baz");
    ASSERT_EQ(trim("     \t foo bar baz\n"), "foo bar baz");
}

/* ----------------------------------------------------------------------------
 * chomp
 * --------------------------------------------------------------------------*/

TEST(chomp, emptyString)
{
    ASSERT_EQ(chomp(""), "");
}

TEST(chomp, removesWhitespace)
{
    ASSERT_EQ(chomp("foo"), "foo");
    ASSERT_EQ(chomp("foo "), "foo");
    ASSERT_EQ(chomp(" foo "), " foo");
    ASSERT_EQ(chomp(" foo bar baz  "), " foo bar baz");
    ASSERT_EQ(chomp("\t foo bar baz\n"), "\t foo bar baz");
}

/* ----------------------------------------------------------------------------
 * quoteStrings
 * --------------------------------------------------------------------------*/

TEST(quoteStrings, empty)
{
    Strings s = {};
    Strings expected = {};

    ASSERT_EQ(quoteStrings(s), expected);
}

TEST(quoteStrings, emptyStrings)
{
    Strings s = {"", "", ""};
    Strings expected = {"''", "''", "''"};
    ASSERT_EQ(quoteStrings(s), expected);
}

TEST(quoteStrings, trivialQuote)
{
    Strings s = {"foo", "bar", "baz"};
    Strings expected = {"'foo'", "'bar'", "'baz'"};

    ASSERT_EQ(quoteStrings(s), expected);
}

TEST(quoteStrings, quotedStrings)
{
    Strings s = {"'foo'", "'bar'", "'baz'"};
    Strings expected = {"''foo''", "''bar''", "''baz''"};

    ASSERT_EQ(quoteStrings(s), expected);
}

/* ----------------------------------------------------------------------------
 * get
 * --------------------------------------------------------------------------*/

TEST(get, emptyContainer)
{
    StringMap s = {};
    auto expected = nullptr;

    ASSERT_EQ(get(s, "one"), expected);
}

TEST(get, getFromContainer)
{
    StringMap s;
    s["one"] = "yi";
    s["two"] = "er";
    auto expected = "yi";

    ASSERT_EQ(*get(s, "one"), expected);
}

TEST(getOr, emptyContainer)
{
    StringMap s = {};
    auto expected = "yi";

    ASSERT_EQ(getOr(s, "one", "yi"), expected);
}

TEST(getOr, getFromContainer)
{
    StringMap s;
    s["one"] = "yi";
    s["two"] = "er";
    auto expected = "yi";

    ASSERT_EQ(getOr(s, "one", "nope"), expected);
}

/* ----------------------------------------------------------------------------
 * markLast
 * --------------------------------------------------------------------------*/

TEST(markLast, empty)
{
    std::vector<int> v;
    std::vector<std::pair<bool, int>> result;
    for (auto [last, x] : markLast(v))
        result.emplace_back(last, x);
    ASSERT_TRUE(result.empty());
}

TEST(markLast, singleElement)
{
    std::vector<int> v{42};
    std::vector<std::pair<bool, int>> result;
    for (auto [last, x] : markLast(v))
        result.emplace_back(last, x);
    ASSERT_EQ(result, (std::vector<std::pair<bool, int>>{{true, 42}}));
}

TEST(markLast, multipleElements)
{
    std::vector<int> v{10, 20, 30};
    std::vector<std::pair<bool, int>> result;
    for (auto [last, x] : markLast(v))
        result.emplace_back(last, x);
    ASSERT_EQ(result, (std::vector<std::pair<bool, int>>{{false, 10}, {false, 20}, {true, 30}}));
}

TEST(markLast, mutateThroughReference)
{
    std::vector<int> v{1, 2, 3};
    for (auto && [last, x] : markLast(v))
        if (last)
            x = 99;
    ASSERT_EQ(v, (std::vector<int>{1, 2, 99}));
}

/* ----------------------------------------------------------------------------
 * stringsToCharPtrs
 * --------------------------------------------------------------------------*/

TEST(stringsToCharPtrs, rejectsNulBytes)
{
    using namespace std::string_literals;
    ASSERT_THAT(
        [&]() { stringsToCharPtrs({"aaa\0bbb"s}); },
        ::testing::ThrowsMessage<nix::Error>(
            testing::HasSubstrIgnoreANSIMatcher("string 'aaa␀bbb' with null (␀) bytes used where it's not allowed"s)));
}

} // namespace nix
