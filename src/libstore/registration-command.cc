#include "nix/store/registration-command.hh"

#include "nix/store/build-result.hh"
#include "nix/store/store-api.hh"
#include "nix/util/topo-sort.hh"

namespace nix {

EffectivePathRegistration mergePathRegistration(
    std::optional<ValidPathInfo> base,
    const ValidPathInfo & incoming,
    time_t acceptedAt)
{
    if (!base) {
        auto info = incoming;
        if (info.registrationTime == 0)
            info.registrationTime = acceptedAt;
        return {.info = std::move(info), .disposition = PathRegistrationDisposition::Insert};
    }

    auto info = incoming;
    info.registrationTime = base->registrationTime;
    info.deriver = base->deriver;
    info.references.insert(base->references.begin(), base->references.end());
    return {.info = std::move(info), .disposition = PathRegistrationDisposition::Update};
}

std::set<Signature> mergeSignatures(
    const std::set<Signature> & base,
    const std::set<Signature> & incoming)
{
    auto merged = base;
    merged.insert(incoming.begin(), incoming.end());
    return merged;
}

UnkeyedRealisation mergeRealisation(
    std::optional<UnkeyedRealisation> base,
    const UnkeyedRealisation & incoming)
{
    if (!base)
        return incoming;

    if (!incoming.isCompatibleWith(*base))
        throw Error(
            "Trying to register a realisation of '%s', but we already have another one locally.",
            incoming.outPath.to_string());

    base->signatures = mergeSignatures(base->signatures, incoming.signatures);
    return std::move(*base);
}

void validateRegistrationGraph(
    const PreparedPathRegistrationGroup & group,
    const StorePathSet & earlierOrDurablePaths)
{
    StorePathSet paths;
    for (const auto & registration : group.paths)
        paths.insert(registration.info.path);

    auto result = topoSort(paths, [&](const StorePath & path) {
        for (const auto & registration : group.paths)
            if (registration.info.path == path)
                return registration.info.references;
        return StorePathSet{};
    });

    if (auto cycle = std::get_if<Cycle<StorePath>>(&result))
        throw BuildError(
            BuildResult::Failure::OutputRejected,
            "cycle detected in the references of '%s' from '%s'",
            cycle->path.to_string(),
            cycle->parent.to_string());

    auto available = earlierOrDurablePaths;
    available.insert(paths.begin(), paths.end());
    for (const auto & registration : group.paths) {
        for (const auto & reference : registration.info.references)
            if (!available.count(reference))
                throw InvalidPath(
                    "path '%s' references path '%s' which is not registered",
                    registration.info.path.to_string(),
                    reference.to_string());
    }
}

uint64_t estimateRegistrationCommandBytes(const PreparedRegistrationCommand & command)
{
    return std::visit([](const auto & command) { return command.estimatedBytes; }, command);
}

} // namespace nix
