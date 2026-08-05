#pragma once
///@file

#include <memory>
#include <span>

#include "nix/store/local-store.hh"
#include "nix/store/registration-broker-protocol.hh"

namespace nix {

using PendingPathSnapshot = RegistrationBrokerPaths;

class RegistrationBrokerClient
{
    struct Impl;
    std::unique_ptr<Impl> impl;

public:
    RegistrationBrokerClient(
        ref<const LocalStoreConfig> config, RegistrationBrokerEndpoint endpoint, size_t maxConnections = 8);
    ~RegistrationBrokerClient();

    RegistrationBrokerClient(const RegistrationBrokerClient &) = delete;
    RegistrationBrokerClient & operator=(const RegistrationBrokerClient &) = delete;

    BrokerSequence acceptPathRegistrationGroup(const ValidPathInfos &);
    BrokerSequence acceptRealisationBatch(std::span<const Realisation>);
    BrokerSequence addSignatures(const StorePath &, const std::set<Signature> &);
    std::optional<ValidPathInfo> queryPendingPathInfo(const StorePath &);
    StorePathSet queryPendingValidity(const StorePathSet &);
    PendingPathSnapshot snapshotPendingPaths();
    StorePathSet snapshotPendingReferrers(const StorePath &);
    StorePathSet queryPendingValidDerivers(const StorePath &);
    std::optional<PreparedDerivationOutputs> queryPendingDerivationOutputs(const StorePath &);
    std::optional<StorePath> queryPendingHashPart(std::string_view);
    std::optional<UnkeyedRealisation> queryPendingRealisation(const DrvOutput &);
    void barrier(BrokerSequence);
    MaintenanceToken beginMaintenance(MaintenanceKind);
    void endMaintenance(MaintenanceToken);
    RegistrationBrokerStats getStats();
};

} // namespace nix
