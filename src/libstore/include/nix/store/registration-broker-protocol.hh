#pragma once
///@file

#include <cstdint>
#include <optional>
#include <unordered_set>
#include <variant>

#include "nix/store/registration-command.hh"
#include "nix/store/store-dir-config.hh"
#include "nix/util/serialise.hh"

namespace nix {

struct RegistrationBrokerEndpoint
{
    std::string socketPath;
    std::string cookie;
    uint64_t epoch;
};

enum class RegistrationBrokerOp : uint64_t {
    Handshake = 1,
    AcceptPathRegistrationGroup,
    AcceptRealisationBatch,
    AddSignatures,
    QueryPendingPathInfo,
    QueryPendingValidity,
    SnapshotPendingPaths,
    SnapshotPendingReferrers,
    QueryPendingValidDerivers,
    QueryPendingDerivationOutputs,
    QueryPendingHashPart,
    QueryPendingRealisation,
    Barrier,
    BeginMaintenance,
    EndMaintenance,
    GetStats,
    Quiesce,
};

struct RegistrationBrokerFrame
{
    uint64_t requestId;
    RegistrationBrokerOp operation;
    std::string payload;
};

constexpr uint64_t registrationBrokerProtocolVersion = 1;
constexpr uint64_t maxRegistrationBrokerFrameSize = 64ULL << 20;

struct RegistrationBrokerHandshake
{
    uint64_t version;
    std::string storeDir;
    std::string stateDir;
    std::string cookie;
    uint64_t epoch;

    bool operator==(const RegistrationBrokerHandshake &) const = default;
};

struct RegistrationBrokerAcceptPathRegistrationGroup
{
    PreparedPathRegistrationGroup group;
};

struct RegistrationBrokerAcceptRealisationBatch
{
    PreparedRealisationBatch batch;
};

struct RegistrationBrokerAddSignatures
{
    AddSignaturesCommand command;
};

struct RegistrationBrokerQueryPendingPathInfo
{
    StorePath path;
};

struct RegistrationBrokerQueryPendingValidity
{
    StorePath path;
};

struct RegistrationBrokerSnapshotPendingPaths
{
    bool operator==(const RegistrationBrokerSnapshotPendingPaths &) const = default;
};

struct RegistrationBrokerSnapshotPendingReferrers
{
    StorePath path;
};

struct RegistrationBrokerQueryPendingValidDerivers
{
    StorePath path;
};

struct RegistrationBrokerQueryPendingDerivationOutputs
{
    StorePath path;
};

struct RegistrationBrokerQueryPendingHashPart
{
    std::string hashPart;
};

struct RegistrationBrokerQueryPendingRealisation
{
    DrvOutput id;
};

struct RegistrationBrokerBarrier
{
    BrokerSequence target = 0;
    bool operator==(const RegistrationBrokerBarrier &) const = default;
};

enum class MaintenanceKind : uint64_t {
    Generic = 0,
    GarbageCollect,
    VerifyStore,
    Vacuum,
    DeleteBuildTrace,
};

using MaintenanceToken = uint64_t;

struct RegistrationBrokerBeginMaintenance
{
    MaintenanceKind kind = MaintenanceKind::Generic;
    bool operator==(const RegistrationBrokerBeginMaintenance &) const = default;
};

struct RegistrationBrokerEndMaintenance
{
    uint64_t token;
};

struct RegistrationBrokerGetStats
{
    bool operator==(const RegistrationBrokerGetStats &) const = default;
};

struct RegistrationBrokerQuiesce
{
    bool operator==(const RegistrationBrokerQuiesce &) const = default;
};

using RegistrationBrokerRequest = std::variant<
    RegistrationBrokerHandshake,
    RegistrationBrokerAcceptPathRegistrationGroup,
    RegistrationBrokerAcceptRealisationBatch,
    RegistrationBrokerAddSignatures,
    RegistrationBrokerQueryPendingPathInfo,
    RegistrationBrokerQueryPendingValidity,
    RegistrationBrokerSnapshotPendingPaths,
    RegistrationBrokerSnapshotPendingReferrers,
    RegistrationBrokerQueryPendingValidDerivers,
    RegistrationBrokerQueryPendingDerivationOutputs,
    RegistrationBrokerQueryPendingHashPart,
    RegistrationBrokerQueryPendingRealisation,
    RegistrationBrokerBarrier,
    RegistrationBrokerBeginMaintenance,
    RegistrationBrokerEndMaintenance,
    RegistrationBrokerGetStats,
    RegistrationBrokerQuiesce>;

struct RegistrationBrokerHandshakeResponse
{
    uint64_t epoch;
    bool operator==(const RegistrationBrokerHandshakeResponse &) const = default;
};

struct RegistrationBrokerAccepted
{
    uint64_t sequence;
};

struct RegistrationBrokerPathInfo
{
    std::optional<ValidPathInfo> info;
};

struct RegistrationBrokerValidity
{
    bool valid;
};

struct RegistrationBrokerPaths
{
    StorePathSet paths;
    uint64_t epoch;
    uint64_t snapshotSequence;
};

struct RegistrationBrokerDerivationOutputs
{
    PreparedDerivationOutputs outputs;
    uint64_t epoch;
    uint64_t snapshotSequence;
};

struct RegistrationBrokerStorePath
{
    std::optional<StorePath> path;
};

struct RegistrationBrokerRealisation
{
    std::optional<Realisation> realisation;
};

struct RegistrationBrokerMaintenanceLease
{
    uint64_t token;
};

struct RegistrationBrokerStats
{
    uint64_t epoch = 0;
    uint64_t lastAcceptedSequence = 0;
    uint64_t lastFlushedSequence = 0;
    uint64_t pendingCommands = 0;
    uint64_t pendingBytes = 0;
    uint64_t acceptedCommands = 0;
    uint64_t acceptedPathOperations = 0;
    uint64_t committedTransactions = 0;
    uint64_t committedCommands = 0;
    uint64_t committedPathOperations = 0;
    uint64_t committedBytes = 0;
    uint64_t maxTransactionPathOperations = 0;
    uint64_t maxTransactionBytes = 0;
    uint64_t maxPendingBytes = 0;
    uint64_t totalDurabilityLatencyMicroseconds = 0;
    uint64_t maxDurabilityLatencyMicroseconds = 0;
    uint64_t busyRetryCount = 0;
    uint64_t busyRetryDelayMilliseconds = 0;
    uint64_t barrierCount = 0;
    uint64_t maintenanceCount = 0;
    bool fatal = false;
};

struct RegistrationBrokerEmpty
{
    bool operator==(const RegistrationBrokerEmpty &) const = default;
};

struct RegistrationBrokerErrorResponse
{
    uint64_t status;
    std::string message;

    bool operator==(const RegistrationBrokerErrorResponse &) const = default;
};

using RegistrationBrokerResponse = std::variant<
    RegistrationBrokerHandshakeResponse,
    RegistrationBrokerAccepted,
    RegistrationBrokerPathInfo,
    RegistrationBrokerValidity,
    RegistrationBrokerPaths,
    RegistrationBrokerDerivationOutputs,
    RegistrationBrokerStorePath,
    RegistrationBrokerRealisation,
    RegistrationBrokerMaintenanceLease,
    RegistrationBrokerStats,
    RegistrationBrokerEmpty,
    RegistrationBrokerErrorResponse>;

/** Connection-local validation; transport owners decide when to reset it. */
class RegistrationBrokerRequestIdValidator
{
    std::unordered_set<uint64_t> requestIds;
public:
    void accept(uint64_t requestId);
};

void writeRegistrationBrokerFrame(Sink & sink, const RegistrationBrokerFrame & frame);
RegistrationBrokerFrame readRegistrationBrokerFrame(Source & source);

RegistrationBrokerFrame makeRegistrationBrokerRequest(
    const StoreDirConfig & store, uint64_t requestId, const RegistrationBrokerRequest & request);
RegistrationBrokerRequest
readRegistrationBrokerRequest(const StoreDirConfig & store, const RegistrationBrokerFrame & frame);

/**
 * Count the exact request-frame body produced by the protocol writer without
 * allocating the complete encoded frame. Values above the protocol limit are
 * reported as `maxRegistrationBrokerFrameSize + 1`.
 */
uint64_t measureRegistrationBrokerPathRegistrationFrameBody(const StoreDirConfig & store, const ValidPathInfos & infos);
uint64_t measureRegistrationBrokerPathRegistrationFrameBody(
    const StoreDirConfig & store, const PreparedPathRegistrationGroup & group);
uint64_t measureRegistrationBrokerRealisationFrameBody(
    const StoreDirConfig & store, const std::vector<Realisation> & realisations);
uint64_t
measureRegistrationBrokerRealisationFrameBody(const StoreDirConfig & store, const PreparedRealisationBatch & batch);
uint64_t measureRegistrationBrokerAddSignaturesFrameBody(
    const StoreDirConfig & store, const StorePath & path, const std::set<Signature> & signatures);

RegistrationBrokerFrame makeRegistrationBrokerResponse(
    const StoreDirConfig & store,
    uint64_t requestId,
    RegistrationBrokerOp operation,
    const RegistrationBrokerResponse & response);
RegistrationBrokerResponse
readRegistrationBrokerResponse(const StoreDirConfig & store, const RegistrationBrokerFrame & frame);

template<typename T>
RegistrationBrokerFrame
makeRegistrationBrokerRequest(const StoreDirConfig & store, uint64_t requestId, const T & request)
{
    return makeRegistrationBrokerRequest(store, requestId, RegistrationBrokerRequest{request});
}

template<typename T>
RegistrationBrokerFrame makeRegistrationBrokerResponse(
    const StoreDirConfig & store, uint64_t requestId, RegistrationBrokerOp operation, const T & response)
{
    return makeRegistrationBrokerResponse(store, requestId, operation, RegistrationBrokerResponse{response});
}

} // namespace nix
