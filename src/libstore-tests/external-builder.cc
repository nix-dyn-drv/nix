#include <gtest/gtest.h>

#include "nix/store/build/derivation-builder.hh"

namespace nix {

TEST(ExternalBuilderConfig, parsesProcessTransport)
{
    auto builder = nlohmann::json::parse(R"({
        "systems": ["x86_64-linux"],
        "program": "/bin/false",
        "args": ["one"],
        "requiredSystemFeatures": ["feature"]
    })")
                       .get<ExternalBuilder>();

    EXPECT_EQ(builder.program, "/bin/false");
    EXPECT_TRUE(builder.socket.empty());
    EXPECT_TRUE(builder.protocol.empty());
    EXPECT_EQ(builder.args, std::vector<std::string>{"one"});
}

TEST(ExternalBuilderConfig, parsesSocketTransport)
{
    auto builder = nlohmann::json::parse(R"({
        "systems": ["x86_64-linux"],
        "socket": "/tmp/nix-external-builder.sock",
        "protocol": "external-build-v1"
    })")
                       .get<ExternalBuilder>();

    EXPECT_TRUE(builder.program.empty());
    EXPECT_EQ(builder.socket, "/tmp/nix-external-builder.sock");
    EXPECT_EQ(builder.protocol, "external-build-v1");
    EXPECT_TRUE(builder.args.empty());

    nlohmann::json encoded = builder;
    EXPECT_EQ(encoded["socket"], "/tmp/nix-external-builder.sock");
    EXPECT_EQ(encoded["protocol"], "external-build-v1");
    EXPECT_FALSE(encoded.contains("program"));
    EXPECT_FALSE(encoded.contains("args"));
}

TEST(ExternalBuilderConfig, parsesBothSocketProtocolVersions)
{
    for (auto protocol : {"external-build-v1", "external-build-v2"}) {
        auto builder =
            nlohmann::json{
                {"systems", {"x86_64-linux"}},
                {"socket", "/tmp/nix-external-builder.sock"},
                {"protocol", protocol},
            }
                .get<ExternalBuilder>();

        EXPECT_EQ(builder.protocol, protocol);
        EXPECT_EQ(nlohmann::json(builder)["protocol"], protocol);
    }
}

TEST(ExternalBuilderConfig, rejectsConflictingTransports)
{
    EXPECT_ANY_THROW(
        nlohmann::json::parse(R"({
        "systems": ["x86_64-linux"],
        "program": "/bin/false",
        "args": [],
        "socket": "/tmp/exec.sock",
        "protocol": "external-build-v1"
    })")
            .get<ExternalBuilder>());
}

TEST(ExternalBuilderConfig, rejectsInvalidSocketTransport)
{
    for (auto text : {
             R"({"systems":["x86_64-linux"],"socket":"relative.sock","protocol":"external-build-v1"})",
             R"({"systems":["x86_64-linux"],"socket":"/tmp/exec.sock"})",
             R"({"systems":["x86_64-linux"],"socket":"/tmp/exec.sock","protocol":"unknown"})",
             R"({"systems":["x86_64-linux"],"socket":"/tmp/exec.sock","protocol":"external-build-v1","args":["bad"]})",
         })
        EXPECT_ANY_THROW(nlohmann::json::parse(text).get<ExternalBuilder>()) << text;
}

} // namespace nix
