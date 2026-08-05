#pragma once
///@file

#include <cstdint>
#include <ctime>
#include <map>
#include <optional>
#include <set>
#include <variant>
#include <vector>

#include "nix/store/path-info.hh"
#include "nix/store/realisation.hh"

namespace nix {

using BrokerSequence = uint64_t;

enum class PathRegistrationDisposition : uint8_t {
    Insert,
    Update,
};

using PreparedDerivationOutputs = std::map<OutputName, StorePath>;

struct PreparedPathRegistration
{
    ValidPathInfo info;
    PathRegistrationDisposition disposition;
    PreparedDerivationOutputs staticOutputs;
};

struct PreparedPathRegistrationGroup
{
    std::vector<PreparedPathRegistration> paths;
    uint64_t estimatedBytes = 0;
};

struct PreparedRealisationBatch
{
    std::vector<Realisation> realisations;
    std::map<DrvOutput, BrokerSequence> pathPrerequisites;
    uint64_t estimatedBytes = 0;
};

struct AddSignaturesCommand
{
    StorePath path;
    std::set<Signature> signatures;
    uint64_t estimatedBytes = 0;
};

using PreparedRegistrationCommand = std::variant<
    PreparedPathRegistrationGroup,
    PreparedRealisationBatch,
    AddSignaturesCommand>;

struct EffectivePathRegistration
{
    ValidPathInfo info;
    PathRegistrationDisposition disposition;
};

EffectivePathRegistration mergePathRegistration(
    std::optional<ValidPathInfo> base,
    const ValidPathInfo & incoming,
    time_t acceptedAt);

std::set<Signature> mergeSignatures(
    const std::set<Signature> & base,
    const std::set<Signature> & incoming);

UnkeyedRealisation mergeRealisation(
    std::optional<UnkeyedRealisation> base,
    const UnkeyedRealisation & incoming);

void validateRegistrationGraph(
    const PreparedPathRegistrationGroup & group,
    const StorePathSet & earlierOrDurablePaths);

uint64_t estimateRegistrationCommandBytes(
    const PreparedRegistrationCommand & command);

} // namespace nix
