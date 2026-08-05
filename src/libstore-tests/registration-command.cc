#include <gtest/gtest.h>

#include "nix/store/build-result.hh"
#include "nix/store/registration-command.hh"

namespace nix {

namespace {

StorePath path(std::string_view name)
{
    return StorePath{"g1w7hy3qg1w7hy3qg1w7hy3qg1w7hy3q-" + std::string(name)};
}

Signature signature(std::string keyName)
{
    return {.keyName = std::move(keyName), .sig = std::string(64, '\0')};
}

ValidPathInfo pathInfo(std::string_view name)
{
    return ValidPathInfo{path(name), UnkeyedValidPathInfo{"/nix/store", Hash::dummy}};
}

} // namespace

TEST(RegistrationCommand, insert_normalises_zero_registration_time)
{
    auto incoming = pathInfo("incoming");

    auto result = mergePathRegistration(std::nullopt, incoming, 12345);

    EXPECT_EQ(result.disposition, PathRegistrationDisposition::Insert);
    EXPECT_EQ(result.info.registrationTime, 12345);
}

TEST(RegistrationCommand, update_preserves_first_registration_time_and_deriver)
{
    auto base = pathInfo("path");
    base.registrationTime = 10;
    base.deriver = path("original.drv");

    auto incoming = pathInfo("path");
    incoming.registrationTime = 20;
    incoming.deriver = path("replacement.drv");

    auto result = mergePathRegistration(base, incoming, 30);

    EXPECT_EQ(result.disposition, PathRegistrationDisposition::Update);
    EXPECT_EQ(result.info.registrationTime, 10);
    EXPECT_EQ(result.info.deriver, base.deriver);
}

TEST(RegistrationCommand, update_applies_conditional_mutable_fields)
{
    auto base = pathInfo("path");
    base.narSize = 99;
    base.ultimate = true;
    base.sigs = {signature("original")};

    auto incoming = pathInfo("path");
    incoming.narSize = 0;
    incoming.ultimate = false;
    incoming.sigs = {};

    auto result = mergePathRegistration(base, incoming, 30);

    EXPECT_EQ(result.info.narSize, 0);
    EXPECT_FALSE(result.info.ultimate);
    EXPECT_TRUE(result.info.sigs.empty());
}

TEST(RegistrationCommand, update_accumulates_references)
{
    auto base = pathInfo("path");
    base.references = {path("first")};

    auto incoming = pathInfo("path");
    incoming.references = {path("second")};

    auto result = mergePathRegistration(base, incoming, 30);

    EXPECT_EQ(result.info.references, (StorePathSet{path("first"), path("second")}));
}

TEST(RegistrationCommand, registration_update_replaces_signatures)
{
    auto base = pathInfo("path");
    base.sigs = {signature("original")};

    auto incoming = pathInfo("path");
    incoming.sigs = {signature("replacement")};

    auto result = mergePathRegistration(base, incoming, 30);

    EXPECT_EQ(result.info.sigs, incoming.sigs);
}

TEST(RegistrationCommand, add_signatures_unions_existing_and_incoming_signatures)
{
    auto existing = std::set<Signature>{signature("original")};
    auto added = std::set<Signature>{signature("incoming")};

    EXPECT_EQ(
        mergeSignatures(existing, added),
        (std::set<Signature>{signature("incoming"), signature("original")}));
}

TEST(RegistrationCommand, compatible_realisation_unions_signatures)
{
    UnkeyedRealisation base{.outPath = path("output"), .signatures = {signature("original")}};
    UnkeyedRealisation incoming{.outPath = path("output"), .signatures = {signature("incoming")}};

    auto result = mergeRealisation(base, incoming);

    EXPECT_EQ(result.outPath, path("output"));
    EXPECT_EQ(result.signatures, (std::set<Signature>{signature("incoming"), signature("original")}));
}

TEST(RegistrationCommand, incompatible_realisation_is_rejected)
{
    UnkeyedRealisation base{.outPath = path("first")};
    UnkeyedRealisation incoming{.outPath = path("second")};

    EXPECT_THROW(mergeRealisation(base, incoming), Error);
}

TEST(RegistrationCommand, graph_allows_references_to_earlier_paths_in_the_group)
{
    auto dependency = pathInfo("dependency");
    auto dependent = pathInfo("dependent");
    dependent.references = {dependency.path};
    PreparedPathRegistrationGroup group{
        .paths = {
            {.info = dependency, .disposition = PathRegistrationDisposition::Insert},
            {.info = dependent, .disposition = PathRegistrationDisposition::Insert},
        },
    };

    EXPECT_NO_THROW(validateRegistrationGraph(group, {}));
}

TEST(RegistrationCommand, graph_allows_acyclic_references_to_later_paths_in_the_group)
{
    auto dependency = pathInfo("dependency");
    auto dependent = pathInfo("dependent");
    dependent.references = {dependency.path};
    PreparedPathRegistrationGroup group{
        .paths = {
            {.info = dependent, .disposition = PathRegistrationDisposition::Insert},
            {.info = dependency, .disposition = PathRegistrationDisposition::Insert},
        },
    };

    EXPECT_NO_THROW(validateRegistrationGraph(group, {}));
}

TEST(RegistrationCommand, graph_rejects_cycles_within_the_group)
{
    auto first = pathInfo("first");
    auto second = pathInfo("second");
    first.references = {second.path};
    second.references = {first.path};
    PreparedPathRegistrationGroup group{
        .paths = {
            {.info = first, .disposition = PathRegistrationDisposition::Insert},
            {.info = second, .disposition = PathRegistrationDisposition::Insert},
        },
    };

    EXPECT_THROW(validateRegistrationGraph(group, {}), BuildError);
}

TEST(RegistrationCommand, graph_rejects_references_missing_from_group_and_durable_paths)
{
    auto incoming = pathInfo("incoming");
    incoming.references = {path("missing")};
    PreparedPathRegistrationGroup group{
        .paths = {{.info = incoming, .disposition = PathRegistrationDisposition::Insert}},
    };

    EXPECT_THROW(validateRegistrationGraph(group, {}), Error);
}

TEST(RegistrationCommand, command_estimate_uses_each_command_payload_estimate)
{
    PreparedRegistrationCommand pathCommand = PreparedPathRegistrationGroup{.estimatedBytes = 11};
    PreparedRegistrationCommand realisationCommand = PreparedRealisationBatch{.estimatedBytes = 22};
    PreparedRegistrationCommand signatureCommand = AddSignaturesCommand{.path = path("path"), .estimatedBytes = 33};

    EXPECT_EQ(estimateRegistrationCommandBytes(pathCommand), 11);
    EXPECT_EQ(estimateRegistrationCommandBytes(realisationCommand), 22);
    EXPECT_EQ(estimateRegistrationCommandBytes(signatureCommand), 33);
}

} // namespace nix
