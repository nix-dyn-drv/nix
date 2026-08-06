#include "nix/util/json-utils.hh"
#include "nix/store/build/derivation-builder.hh"

namespace nlohmann {

nix::ExternalBuilder adl_serializer<nix::ExternalBuilder>::from_json(const json & json)
{
    using namespace nix;
    auto obj = getObject(json);
    auto program = obj.contains("program")
                       ? std::filesystem::path{getString(valueAt(obj, "program"))}
                       : std::filesystem::path{};
    auto socket = obj.contains("socket")
                      ? std::filesystem::path{getString(valueAt(obj, "socket"))}
                      : std::filesystem::path{};
    auto protocol = obj.contains("protocol") ? getString(valueAt(obj, "protocol")) : std::string{};
    auto args = obj.contains("args") ? static_cast<std::vector<std::string>>(valueAt(obj, "args"))
                                     : std::vector<std::string>{};

    if (program.empty() == socket.empty())
        throw Error("external builder must set exactly one of 'program' and 'socket'");
    if (!socket.empty()) {
        if (!socket.is_absolute())
            throw Error("external builder socket path must be absolute");
        if (protocol != "external-build-v1")
            throw Error("external builder socket protocol must be 'external-build-v1'");
        if (!args.empty())
            throw Error("external builder socket entry cannot set 'args'");
    } else if (!protocol.empty())
        throw Error("external builder process entry cannot set 'protocol'");

    return ExternalBuilder{
        .systems = valueAt(obj, "systems"),
        .program = std::move(program),
        .args = std::move(args),
        .socket = std::move(socket),
        .protocol = std::move(protocol),
        .requiredSystemFeatures = obj.contains("requiredSystemFeatures")
                                      ? static_cast<StringSet>(valueAt(obj, "requiredSystemFeatures"))
                                      : StringSet{},
    };
}

void adl_serializer<nix::ExternalBuilder>::to_json(json & json, const nix::ExternalBuilder & eb)
{
    json = {
        {"systems", eb.systems},
        {"requiredSystemFeatures", eb.requiredSystemFeatures},
    };
    if (!eb.socket.empty()) {
        json["socket"] = eb.socket;
        json["protocol"] = eb.protocol;
    } else {
        json["program"] = eb.program;
        json["args"] = eb.args;
    }
}

} // namespace nlohmann

namespace nix {

void BuilderFailureError::anchor() {}

void DerivationBuilder::anchor() {}

DerivationBuilderCallbacks::~DerivationBuilderCallbacks() {}

} // namespace nix
