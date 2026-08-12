#include <gtest/gtest.h>
#include <utility>
#include <nlohmann/json.hpp>

#include "nix/store/derivations.hh"
#include "nix/store/derivation-options.hh"
#include "nix/store/derivation/aterm.hh"
#include "nix/store/derivation/elaborate.hh"
#include "nix/store/downstream-placeholder.hh"
#include "nix/store/parsed-derivations.hh"
#include "nix/store/tests/libstore.hh"
#include "nix/util/tests/json-characterization.hh"

namespace nix {

class TryResolveTest : public LibStoreTest, public CharacterizationTest
{
    std::filesystem::path unitTestData = getUnitTestData() / "derivation" / "try-resolve";

public:

    /**
     * A simple in-memory *derived* build trace. (e.g. we have
     * `SingleDerivedPath::Built` not `StorePath` keys, because that is
     * how the `tryResolved` callback works.)
     *
     * For a real-world build trace, derived build traces are much more
     * work to get correct, and should be at most a caching layer atop
     * an underlying source-of-truth build trace. (This is as described
     * in the manual.)
     *
     * However, this is just for some simple in-memory unit tests, with
     * tiny amounts of data we can hand-review, so it's fine. The point
     * is unit testing `tryResolve`, not unit testing "deep queries"
     * from a non-derived build trace (what is done in
     * `outputs-query.cc`) anyways --- that would be a separate unit
     * test.
     */
    struct BuildTrace
    {
        std::map<SingleDerivedPath::Built, StorePath> dict;

        bool operator==(const BuildTrace &) const = default;
    };

protected:

    EnableExperimentalFeature caFeature{"ca-derivations"};

    std::filesystem::path goldenMaster(std::string_view testStem) const override
    {
        return unitTestData / testStem;
    }

    /**
     * Just here because we do this a few times in a tests.
     */
    static DerivationOutput caFloatingOutput()
    {
        return DerivationOutput{DerivationOutput::CAFloating{
            .method = ContentAddressMethod::Raw::NixArchive,
            .hashAlgo = HashAlgorithm::SHA256,
        }};
    }

    /**
     * Build a callback from a BuildTrace lookup.
     */
    static auto makeCallback(const BuildTrace & table)
    {
        return
            [&table](const ref<const SingleDerivedPath> & drvPath, const std::string & outputName) -> std::optional<StorePath> {
                if (auto p = get(table.dict, SingleDerivedPath::Built{drvPath, outputName}))
                    return *p;
                return std::nullopt;
            };
    }

    /**
     * Helper for the `exportReferencesGraph` + placeholder subpath tests.
     */
    void exportRefGraphSubpathTest(std::string_view stem, const Derivation & drv, const StructuredAttrs * parsed);

    /**
     * Checkpoint before/buildTrace/after and assert the resolved derivation
     * matches expected.
     */
    void resolveExpect(
        std::string_view stem, const Derivation & drv, const BuildTrace & buildTrace, const BasicDerivation & expected)
    {
        nix::checkpointJson(*this, std::string{stem} + "-before", drv);
        nix::checkpointJson(*this, std::string{stem} + "-buildTrace", buildTrace);

        auto resolved = tryResolve(drv, *store, makeCallback(buildTrace));
        ASSERT_TRUE(resolved);

        nix::checkpointJson(*this, std::string{stem} + "-after", *resolved);

        EXPECT_EQ(*resolved, expected);
    }
};

} // namespace nix

JSON_IMPL(nix::TryResolveTest::BuildTrace);

namespace nlohmann {

using nix::SingleDerivedPath;
using nix::StorePath;
using nix::TryResolveTest;

void adl_serializer<TryResolveTest::BuildTrace>::to_json(json & j, const TryResolveTest::BuildTrace & t)
{
    j = t.dict;
}

TryResolveTest::BuildTrace adl_serializer<TryResolveTest::BuildTrace>::from_json(const json & j)
{
    return TryResolveTest::BuildTrace{
        .dict = j.get<std::map<SingleDerivedPath::Built, StorePath>>(),
    };
}

} // namespace nlohmann

namespace nix {

TEST_F(TryResolveTest, noInputs)
{
    resolveExpect(
        "no-inputs",
        [&] {
            return Derivation{
                .name = "no-inputs",
                .outputs = {{"out", {.output = caFloatingOutput()}}},
                .platform = "x86_64-linux",
                .builder = "/bin/bash",
                .env = {{"FOO", {.value = "bar"}}},
            };
        }(),
        {},
        [&] {
            BasicDerivation expected;
            expected.name = "no-inputs";
            expected.platform = "x86_64-linux";
            expected.builder = "/bin/bash";
            expected.outputs = {{"out", {.output = caFloatingOutput()}}};
            expected.env = {{"FOO", {.value = "bar"}}};
            return expected;
        }());
}

TEST_F(TryResolveTest, withInputs)
{
    // dep1 has two outputs (out, dev), dep2 has one (out)
    StorePath dep1DrvPath{"g1w7hy3qg1w7hy3qg1w7hy3qg1w7hy3q-dep1.drv"};
    StorePath dep1OutPath{"f1w7hy3qg1w7hy3qg1w7hy3qg1w7hy3q-dep1-out"};
    StorePath dep1DevPath{"j1w7hy3qg1w7hy3qg1w7hy3qg1w7hy3q-dep1-dev"};
    StorePath dep2DrvPath{"h1w7hy3qg1w7hy3qg1w7hy3qg1w7hy3q-dep2.drv"};
    StorePath dep2OutPath{"i1w7hy3qg1w7hy3qg1w7hy3qg1w7hy3q-dep2-out"};

    auto placeholder1Out = DownstreamPlaceholder::unknownCaOutput(dep1DrvPath, "out").render();
    auto placeholder1Dev = DownstreamPlaceholder::unknownCaOutput(dep1DrvPath, "dev").render();
    auto placeholder2Out = DownstreamPlaceholder::unknownCaOutput(dep2DrvPath, "out").render();

    std::map<std::string, derivation::OutputWithOptions<SingleDerivedPath, DerivationOutput>, std::less<>>
        multiOutputs = {
            {"out", {.output = caFloatingOutput()}},
            {"dev", {.output = caFloatingOutput()}},
        };

    auto dep1DrvPathRef = makeConstantStorePathRef(dep1DrvPath);
    auto dep2DrvPathRef = makeConstantStorePathRef(dep2DrvPath);

    resolveExpect(
        "with-inputs",
        Derivation{
            .name = "with-inputs",
            .outputs = multiOutputs,
            .inputs{
                SingleDerivedPath::Built{
                    .drvPath = dep1DrvPathRef,
                    .output = "out",
                },
                SingleDerivedPath::Built{
                    .drvPath = dep1DrvPathRef,
                    .output = "dev",
                },
                SingleDerivedPath::Built{
                    .drvPath = dep2DrvPathRef,
                    .output = "out",
                },
            },
            .platform = "x86_64-linux",
            .builder = "/bin/bash",
            .env =
                {
                    {"DEP1_OUT", {.value = "prefix-" + placeholder1Out + "-suffix"}},
                    {"DEP1_DEV", {.value = placeholder1Dev}},
                    {"DEP2", {.value = placeholder2Out}},
                },
            .structuredAttrs = StructuredAttrs{{
                {"dep1out", placeholder1Out},
                {"nested", nlohmann::json::object({{"dep2", "before " + placeholder2Out + " after"}})},
            }},
        },
        {.dict{
            {
                SingleDerivedPath::Built{
                    .drvPath = dep1DrvPathRef,
                    .output = "out",
                },
                dep1OutPath,
            },
            {
                SingleDerivedPath::Built{
                    .drvPath = dep1DrvPathRef,
                    .output = "dev",
                },
                dep1DevPath,
            },
            {
                SingleDerivedPath::Built{
                    .drvPath = dep2DrvPathRef,
                    .output = "out",
                },
                dep2OutPath,
            },
        }},
        [&] {
            BasicDerivation expected;
            expected.name = "with-inputs";
            expected.platform = "x86_64-linux";
            expected.builder = "/bin/bash";
            for (auto & [outputName, output] : multiOutputs)
                expected.outputs.insert_or_assign(
                    outputName, decltype(expected.outputs)::mapped_type{.output = output.output});
            expected.inputs = {dep1OutPath, dep1DevPath, dep2OutPath};
            expected.env = {
                {"DEP1_OUT", {.value = "prefix-" + store->printStorePath(dep1OutPath) + "-suffix"}},
                {"DEP1_DEV", {.value = store->printStorePath(dep1DevPath)}},
                {"DEP2", {.value = store->printStorePath(dep2OutPath)}},
            };
            expected.structuredAttrs = StructuredAttrs{{
                {"dep1out", store->printStorePath(dep1OutPath)},
                {"nested",
                 nlohmann::json::object({{"dep2", "before " + store->printStorePath(dep2OutPath) + " after"}})},
            }};
            return expected;
        }());
}

TEST_F(TryResolveTest, resolutionFailure)
{
    StorePath depDrvPath{"g1w7hy3qg1w7hy3qg1w7hy3qg1w7hy3q-dep.drv"};

    Derivation drv{
        .name = "resolution-failure",
        .outputs = {{"out", {.output = caFloatingOutput()}}},
        .inputs{
            SingleDerivedPath::Built{
                .drvPath = makeConstantStorePathRef(depDrvPath),
                .output = "out",
            },
        },
        .platform = "x86_64-linux",
        .builder = "/bin/bash",
    };

    BuildTrace buildTrace;

    checkpointJson(*this, "resolution-failure-before", drv);
    checkpointJson(*this, "resolution-failure-buildTrace", buildTrace);

    auto resolved = tryResolve(drv, *store, makeCallback(buildTrace));
    EXPECT_FALSE(resolved);
}

/**
 * Test that elaboration can parse
 * `exportReferencesGraph` entries that reference a CA derivation output
 * with a subpath appended (e.g. `${dep}/foo`), and that the parsed
 * options resolve correctly.
 *
 * Regression test for #15003: the placeholder + subpath was not found
 * in the placeholder map (exact-match only), and the fallback to
 * `toStorePath()` failed because placeholders don't start with
 * `/nix/store/`.
 */
void TryResolveTest::exportRefGraphSubpathTest(
    std::string_view stem, const Derivation & drv, const StructuredAttrs * parsed)
{
    StorePath depDrvPath{"g1w7hy3qg1w7hy3qg1w7hy3qg1w7hy3q-dep.drv"};
    StorePath depOutPath{"f1w7hy3qg1w7hy3qg1w7hy3qg1w7hy3q-dep-out"};

    nix::checkpointJson(*this, std::string{stem} + "-before", drv);

    Derivation drvWithOpts = drv;
    drvWithOpts.structuredAttrs = parsed ? std::optional{*parsed} : std::nullopt;
    drvWithOpts = derivation::ATerm::lower(drvWithOpts).elaborate(*store, drvWithOpts.name);

    nix::checkpointJson(*this, std::string{stem} + "-before-options", drvWithOpts);

    SingleDerivedPath expectedPath = SingleDerivedPath::Built{
        .drvPath = makeConstantStorePathRef(depDrvPath),
        .output = "out",
    };

    ASSERT_EQ(drvWithOpts.options.exportReferencesGraph.size(), 1);
    auto it = drvWithOpts.options.exportReferencesGraph.find("refs");
    ASSERT_NE(it, drvWithOpts.options.exportReferencesGraph.end());
    ASSERT_EQ(it->second.size(), 1);
    EXPECT_EQ(*it->second.begin(), expectedPath);

    // Also test that resolution works
    BuildTrace buildTrace{.dict{
        {
            SingleDerivedPath::Built{
                .drvPath = makeConstantStorePathRef(depDrvPath),
                .output = "out",
            },
            depOutPath,
        },
    }};

    nix::checkpointJson(*this, std::string{stem} + "-buildTrace", buildTrace);

    auto resolved = tryResolve(drvWithOpts, *store, makeCallback(buildTrace));
    ASSERT_TRUE(resolved);

    nix::checkpointJson(*this, std::string{stem} + "-resolved", *resolved);

    /* Resolution maps the option fields too: the placeholders have
       been substituted with concrete store paths. */
    EXPECT_EQ(
        resolved->options.exportReferencesGraph,
        (decltype(resolved->options.exportReferencesGraph){{"refs", std::set<StorePath>{depOutPath}}}));
}

TEST_F(TryResolveTest, exportReferencesGraphPlaceholderSubpath)
{
    StorePath depDrvPath{"g1w7hy3qg1w7hy3qg1w7hy3qg1w7hy3q-dep.drv"};
    auto placeholder = DownstreamPlaceholder::unknownCaOutput(depDrvPath, "out").render();

    Derivation drv{
        .name = "export-ref-subpath",
        .outputs = {{"out", {.output = caFloatingOutput()}}},
        .inputs{
            SingleDerivedPath::Built{
                .drvPath = makeConstantStorePathRef(depDrvPath),
                .output = "out",
            },
        },
        .platform = "x86_64-linux",
        .builder = "/bin/bash",
        .env = {{"exportReferencesGraph", {.value = "refs " + placeholder + "/foo"}}},
    };

    exportRefGraphSubpathTest("export-ref-subpath", drv, nullptr);
}

TEST_F(TryResolveTest, exportReferencesGraphPlaceholderSubpath_structuredAttrs)
{
    StorePath depDrvPath{"g1w7hy3qg1w7hy3qg1w7hy3qg1w7hy3q-dep.drv"};
    auto placeholder = DownstreamPlaceholder::unknownCaOutput(depDrvPath, "out").render();

    Derivation drv{
        .name = "export-ref-subpath-sa",
        .outputs = {{"out", {.output = caFloatingOutput()}}},
        .inputs{
            SingleDerivedPath::Built{
                .drvPath = makeConstantStorePathRef(depDrvPath),
                .output = "out",
            },
        },
        .platform = "x86_64-linux",
        .builder = "/bin/bash",
        .structuredAttrs = StructuredAttrs{{
            {
                "exportReferencesGraph",
                nlohmann::json::object({{"refs", nlohmann::json::array({placeholder + "/foo"})}}),
            },
        }},
    };

    exportRefGraphSubpathTest("export-ref-subpath-sa", drv, &*drv.structuredAttrs);
}

/* ----------------------------------------------------------------------------
 * StructuredAttrs copy semantics
 *
 * Copying deliberately leaves the copy's DOM cache COLD when the raw bytes come
 * along, because the DOM is reconstructible from them. That must be invisible:
 * a copy has to compare equal, unparse identically, and read identically. These
 * pin that, so the optimisation cannot quietly become a correctness bug.
 * --------------------------------------------------------------------------*/

TEST(StructuredAttrsCopy, copyIsValueEqualWithColdCache)
{
    auto encoded = R"({"b":"two","a":"one","nested":{"k":[1,2,3]}})";
    auto orig = StructuredAttrs::parse(std::string_view{encoded});

    auto copy = orig;

    /* Equal by value even though the copy has not built a DOM. */
    ASSERT_EQ(copy, orig);
    /* And the bytes it hands back are the ones it was given, verbatim. */
    ASSERT_EQ(copy.unparse().second, encoded);
    ASSERT_EQ(copy.unparse().second, orig.unparse().second);
    /* Reading through the copy builds its own DOM and agrees. */
    ASSERT_EQ(copy.dom(), orig.dom());
}

TEST(StructuredAttrsCopy, copyIsIndependentAfterRewrite)
{
    auto encoded = R"({"path":"/AAAA","other":"keep"})";
    auto orig = StructuredAttrs::parse(std::string_view{encoded});
    /* Read the ORIGINAL first, through the CONST overload: that materializes the
       DOM while leaving the bytes in place, which is the state `DerivationOptions`
       leaves every derivation in (it holds a `const StructuredAttrs *`) and the
       exact case the copy is specialised for. Reading through the NON-const
       overload would instead drop the bytes -- pinned by the next test, and the
       distinction is easy to get wrong: writing `orig.dom()` here silently
       selects the mutating overload. */
    ASSERT_TRUE(std::as_const(orig).dom().contains("path"));

    auto copy = orig;
    StringMap rewrites{{"/AAAA", "/nix/store/bbbb-x"}};
    copy.rewrite(rewrites);

    /* Verbatim bytes, in the original key order -- proof the rewrite went through
       `rawEncoded` and not a DOM round trip, which would re-emit keys sorted. */
    ASSERT_EQ(copy.unparse().second, R"({"path":"/nix/store/bbbb-x","other":"keep"})");
    /* The original must be untouched by the copy's rewrite. */
    ASSERT_EQ(orig.unparse().second, encoded);
    ASSERT_NE(copy, orig);
}

/* The mutating `dom()` drops the bytes, because a caller that can change the DOM
   makes them stale. After that a copy has only the DOM to duplicate, and both
   `rewrite()` and `unparse()` must fall back to the round trip -- which re-emits
   keys in `std::map` order. Pinned because the fast paths above are selected by
   `rawEncoded` being present, so its lifetime IS the optimisation's precondition. */
TEST(StructuredAttrsCopy, mutableDomAccessDropsBytesAndForcesRoundTrip)
{
    auto encoded = R"({"path":"/AAAA","other":"keep"})";
    auto orig = StructuredAttrs::parse(std::string_view{encoded});

    (void) orig.dom(); // non-const: drops rawEncoded

    auto copy = orig;
    StringMap rewrites{{"/AAAA", "/nix/store/bbbb-x"}};
    copy.rewrite(rewrites);

    /* Same VALUE as the fast path, but serialized from the DOM, hence sorted. */
    ASSERT_EQ(copy.unparse().second, R"({"other":"keep","path":"/nix/store/bbbb-x"})");
    ASSERT_EQ(copy.dom().at("path"), "/nix/store/bbbb-x");
    ASSERT_EQ(orig.dom().at("path"), "/AAAA");
}

TEST(StructuredAttrsCopy, copyOfMutatedDomStillWorks)
{
    auto orig = StructuredAttrs::parse(std::string_view{R"({"a":"one"})"});
    /* Mutable access drops the bytes; the DOM is then the only representation,
       so a copy has no choice but to duplicate it. */
    orig.dom()["a"] = "changed";

    auto copy = orig;
    ASSERT_EQ(copy, orig);
    ASSERT_EQ(copy.dom().at("a"), "changed");
}

} // namespace nix
