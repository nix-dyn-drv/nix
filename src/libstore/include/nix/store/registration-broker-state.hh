#pragma once
///@file

#include <chrono>
#include <exception>
#include <memory>
#include <optional>
#include <set>
#include <stop_token>
#include <string>
#include <vector>

#include "nix/store/registration-broker-protocol.hh"

namespace nix {

class RegistrationBrokerAdmissionSource
{
public:
    virtual std::optional<ValidPathInfo> queryPathInfo(const StorePath &) = 0;
    virtual bool isValidPath(const StorePath &) = 0;
    virtual std::optional<UnkeyedRealisation> queryRealisation(const DrvOutput &) = 0;
    virtual PreparedDerivationOutputs prepareDerivationOutputs(const ValidPathInfo &) = 0;
    virtual ~RegistrationBrokerAdmissionSource() = default;
};

struct RegistrationBrokerLimits
{
    std::chrono::milliseconds flushDelay{100};
    uint64_t flushPaths = 2048;
    uint64_t flushBytes = 16ULL << 20;
    uint64_t transactionPaths = 16384;
    uint64_t transactionBytes = 64ULL << 20;
    uint64_t maxPendingBytes = 256ULL << 20;
};

struct FlushBatch
{
    BrokerSequence through = 0;
    std::vector<PreparedRegistrationCommand> commands;
    uint64_t pathCount = 0;
    uint64_t serializedBytes = 0;

    bool empty() const noexcept
    {
        return commands.empty();
    }
};

class RegistrationBrokerState
{
    struct Impl;
    std::unique_ptr<Impl> impl;

public:
    explicit RegistrationBrokerState(uint64_t epoch, RegistrationBrokerLimits limits = {});
    RegistrationBrokerState(uint64_t epoch, std::string storeDir, RegistrationBrokerLimits limits = {});
    ~RegistrationBrokerState();

    RegistrationBrokerState(const RegistrationBrokerState &) = delete;
    RegistrationBrokerState & operator=(const RegistrationBrokerState &) = delete;

    BrokerSequence acceptPathRegistrationGroup(ValidPathInfos infos, RegistrationBrokerAdmissionSource & source);
    /** `encodedFrameBytes` is the transport-observed frame body size, when available. */
    BrokerSequence acceptPathRegistrationGroup(
        ValidPathInfos infos, RegistrationBrokerAdmissionSource & source, std::optional<uint64_t> encodedFrameBytes);
    BrokerSequence
    acceptRealisationBatch(std::vector<Realisation> realisations, RegistrationBrokerAdmissionSource & source);
    /** `encodedFrameBytes` is the transport-observed frame body size, when available. */
    BrokerSequence acceptRealisationBatch(
        std::vector<Realisation> realisations,
        RegistrationBrokerAdmissionSource & source,
        std::optional<uint64_t> encodedFrameBytes);
    BrokerSequence
    addSignatures(StorePath path, std::set<Signature> signatures, RegistrationBrokerAdmissionSource & source);
    /** `encodedFrameBytes` is the transport-observed frame body size, when available. */
    BrokerSequence addSignatures(
        StorePath path,
        std::set<Signature> signatures,
        RegistrationBrokerAdmissionSource & source,
        std::optional<uint64_t> encodedFrameBytes);

    std::optional<ValidPathInfo> queryPendingPathInfo(const StorePath & path) const;
    bool queryPendingValidity(const StorePath & path) const;
    RegistrationBrokerPaths snapshotPendingPaths() const;
    RegistrationBrokerPaths snapshotPendingReferrers(const StorePath & path) const;
    RegistrationBrokerPaths queryPendingValidDerivers(const StorePath & path) const;
    RegistrationBrokerDerivationOutputs queryPendingDerivationOutputs(const StorePath & path) const;
    std::optional<StorePath> queryPendingHashPart(std::string_view hashPart) const;
    std::optional<Realisation> queryPendingRealisation(const DrvOutput & id) const;

    FlushBatch selectFlushBatch(bool force);
    void completeFlush(BrokerSequence through);
    void completeFlush(BrokerSequence through, std::chrono::steady_clock::time_point durableAt);
    void recordBusyRetry();
    void recordBusyRetryDelay(std::chrono::milliseconds elapsed);
    bool waitForFlushRequest(std::stop_token stopToken = {});
    void notifyFlushWaiters();

    void fail(std::exception_ptr error);
    void abortFlusher(std::exception_ptr error);
    bool waitForFatal(std::stop_token stopToken = {});
    void barrier(BrokerSequence through);
    void quiesce();
    void quiesceAndDrain();

    uint64_t beginMaintenance();
    void endMaintenance(uint64_t token);

    RegistrationBrokerStats getStats() const;
    uint64_t blockedAdmissions() const;
};

} // namespace nix
