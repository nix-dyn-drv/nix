#pragma once
///@file

#include <mutex>
#include <functional>

#include "nix/store/local-store.hh"
#include "nix/store/registration-broker-client.hh"
#include "nix/store/registration-broker-database.hh"

namespace nix {

struct WriteBackLocalStoreConfig : virtual LocalStoreConfig
{
private:
    void anchor() override;
    mutable std::mutex endpointMutex;
    mutable std::optional<RegistrationBrokerEndpoint> endpoint;
    void loadRegistrationBrokerEndpointFromEnvironment();

public:
    WriteBackLocalStoreConfig(const Params & params)
        : WriteBackLocalStoreConfig("", params)
    {
    }

    WriteBackLocalStoreConfig(const std::filesystem::path & path, const Params & params)
        : StoreConfig(params, FilePathType::Native)
        , LocalFSStoreConfig(path, params)
        , LocalStoreConfig(path, params)
    {
        pathInfoCacheSize = 0;
        loadRegistrationBrokerEndpointFromEnvironment();
    }

    Setting<size_t> registrationReaderConnections{
        this, 8, "registration-reader-connections", "Number of broker SQLite reader connections."};
    Setting<uint64_t> registrationFlushDelay{
        this, 100, "registration-flush-delay", "Maximum registration coalescing delay in milliseconds."};
    Setting<uint64_t> registrationFlushPaths{
        this, 2048, "registration-flush-paths", "Pending path operations that trigger a flush."};
    Setting<uint64_t> registrationFlushBytes{
        this, 16ULL << 20, "registration-flush-bytes", "Pending bytes that trigger a flush."};
    Setting<uint64_t> registrationTransactionPaths{
        this, 16384, "registration-transaction-paths", "Soft path limit for one broker transaction."};
    Setting<uint64_t> registrationTransactionBytes{
        this, 64ULL << 20, "registration-transaction-bytes", "Soft byte limit for one broker transaction."};
    Setting<uint64_t> registrationMaxPendingBytes{
        this, 256ULL << 20, "registration-max-pending-bytes", "Hard bound for accepted pending metadata."};
    Setting<uint64_t> registrationRetryMaxDelay{
        this, 1000, "registration-retry-max-delay", "Maximum SQLite retry delay in milliseconds."};

    static const std::string name() { return "Local Write-back Store"; }
    static std::optional<ExperimentalFeature> experimentalFeature() { return Xp::WriteBackStore; }
    static StringSet uriSchemes() { return {"local-writeback"}; }
    static std::string doc();

    ref<Store> openStore() const override;
    StoreReference getReference() const override;

    void injectRegistrationBrokerEndpoint(RegistrationBrokerEndpoint endpoint) const;
    RegistrationBrokerEndpoint getRegistrationBrokerEndpoint() const;
    RegistrationBrokerLimits brokerLimits() const;
    RegistrationBrokerFlusherConfig brokerFlusherConfig() const;
};

struct WriteBackLocalStore : virtual LocalStore
{
    using Config = WriteBackLocalStoreConfig;
    ref<const Config> writeBackConfig;
    RegistrationBrokerClient broker;
    std::recursive_mutex maintenanceMutex;

    explicit WriteBackLocalStore(ref<const Config> config);

private:
    void anchor() override;
    bool isValidPathUncached(const StorePath & path) override;
    StorePathSet queryValidPaths(const StorePathSet &, SubstituteFlag = NoSubstitute) override;
    StorePathSet queryAllValidPaths() override;
    void queryPathInfoUncached(
        const StorePath &, Callback<std::shared_ptr<const ValidPathInfo>> callback) noexcept override;
    void queryReferrers(const StorePath &, StorePathSet &) override;
    StorePathSet queryValidDerivers(const StorePath &) override;
    std::map<std::string, std::optional<StorePath>>
    queryStaticPartialDerivationOutputMap(const StorePath &) override;
    std::optional<StorePath> queryPathFromHashPart(const std::string &) override;
    void queryRealisationUncached(
        const DrvOutput &, Callback<std::shared_ptr<const UnkeyedRealisation>> callback) noexcept override;

    void registerValidPaths(const ValidPathInfos &) override;
    void registerDrvOutputUnchecked(const Realisation &) override;
    void addSignatures(const StorePath &, const std::set<Signature> &) override;
    void collectGarbage(const GCOptions &, GCResults &) override;
    void deleteBuildTraces(const std::set<DrvOutput> &) override;
    bool verifyStore(bool checkContents, RepairFlag repair) override;

    bool inMaintenance() const;
    void runMaintenance(MaintenanceKind, const std::function<void()> &);
};

} // namespace nix
