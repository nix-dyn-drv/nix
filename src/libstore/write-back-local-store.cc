#include "nix/store/write-back-local-store.hh"

#include <algorithm>

#include "nix/store/store-registration.hh"
#include "nix/util/callback.hh"
#include "nix/util/environment-variables.hh"

namespace nix {

namespace {
thread_local std::vector<const WriteBackLocalStore *> maintenanceStores;
}

void WriteBackLocalStoreConfig::anchor() {}
void WriteBackLocalStore::anchor() {}

std::string WriteBackLocalStoreConfig::doc()
{
    return
#include "write-back-local-store.md"
        ;
}

ref<Store> WriteBackLocalStoreConfig::openStore() const
{
    (void) getRegistrationBrokerEndpoint();
    return make_ref<WriteBackLocalStore>(
        ref{std::dynamic_pointer_cast<const WriteBackLocalStoreConfig>(shared_from_this())});
}

StoreReference WriteBackLocalStoreConfig::getReference() const
{
    return {
        .variant = StoreReference::Specified{.scheme = *uriSchemes().begin()},
        .params = getQueryParams(),
    };
}

void WriteBackLocalStoreConfig::injectRegistrationBrokerEndpoint(RegistrationBrokerEndpoint value) const
{
    std::lock_guard lock{endpointMutex};
    endpoint = std::move(value);
}

void WriteBackLocalStoreConfig::loadRegistrationBrokerEndpointFromEnvironment()
{
    auto socket = getEnv("_NIX_WRITE_BACK_BROKER_SOCKET");
    auto cookie = getEnv("_NIX_WRITE_BACK_BROKER_COOKIE");
    auto rawEpoch = getEnv("_NIX_WRITE_BACK_BROKER_EPOCH");
    if (!socket && !cookie && !rawEpoch)
        return;
    if (!socket || !cookie || !rawEpoch)
        throw Error("incomplete inherited local-writeback broker capability");
    auto epoch = string2Int<uint64_t>(*rawEpoch);
    if (!epoch || *epoch == 0)
        throw Error("invalid inherited local-writeback broker epoch");
    endpoint = RegistrationBrokerEndpoint{
        .socketPath = std::move(*socket),
        .cookie = std::move(*cookie),
        .epoch = *epoch,
    };
}

RegistrationBrokerEndpoint WriteBackLocalStoreConfig::getRegistrationBrokerEndpoint() const
{
    std::lock_guard lock{endpointMutex};
    if (!endpoint)
        throw Error(
            "the local-writeback store is daemon-only; configure the Nix daemon with this store scheme so it can "
            "inject a registration broker endpoint");
    return *endpoint;
}

RegistrationBrokerLimits WriteBackLocalStoreConfig::brokerLimits() const
{
    return {
        .flushDelay = std::chrono::milliseconds{registrationFlushDelay.get()},
        .flushPaths = registrationFlushPaths.get(),
        .flushBytes = registrationFlushBytes.get(),
        .transactionPaths = registrationTransactionPaths.get(),
        .transactionBytes = registrationTransactionBytes.get(),
        .maxPendingBytes = registrationMaxPendingBytes.get(),
    };
}

RegistrationBrokerFlusherConfig WriteBackLocalStoreConfig::brokerFlusherConfig() const
{
    return {.retryInitialDelay = std::chrono::milliseconds{1},
            .retryMaxDelay = std::chrono::milliseconds{registrationRetryMaxDelay.get()}};
}

WriteBackLocalStore::WriteBackLocalStore(ref<const Config> config)
    : Store{*config}
    , LocalFSStore{*config}
    , LocalStore{static_cast<ref<const LocalStore::Config>>(config), LocalStoreDatabaseAccess::BrokerClient}
    , writeBackConfig{config}
    , broker{static_cast<ref<const LocalStore::Config>>(config), config->getRegistrationBrokerEndpoint(),
             config->registrationReaderConnections.get()}
{
}

bool WriteBackLocalStore::isValidPathUncached(const StorePath & path)
{
    if (LocalStore::isValidPathUncached(path))
        return true;
    if (broker.queryPendingValidity({path}).contains(path))
        return true;
    return LocalStore::isValidPathUncached(path);
}

StorePathSet WriteBackLocalStore::queryValidPaths(const StorePathSet & paths, SubstituteFlag maybeSubstitute)
{
    auto result = LocalStore::queryValidPaths(paths, maybeSubstitute);
    auto unresolved = paths;
    for (const auto & path : result)
        unresolved.erase(path);
    auto pending = broker.queryPendingValidity(unresolved);
    result.insert(pending.begin(), pending.end());
    unresolved.clear();
    for (const auto & path : paths)
        if (!result.contains(path))
            unresolved.insert(path);
    auto rechecked = LocalStore::queryValidPaths(unresolved, maybeSubstitute);
    result.insert(rechecked.begin(), rechecked.end());
    return result;
}

StorePathSet WriteBackLocalStore::queryAllValidPaths()
{
    auto pending = broker.snapshotPendingPaths();
    auto result = LocalStore::queryAllValidPaths();
    result.insert(pending.paths.begin(), pending.paths.end());
    return result;
}

void WriteBackLocalStore::queryPathInfoUncached(
    const StorePath & path, Callback<std::shared_ptr<const ValidPathInfo>> callback) noexcept
{
    try {
        if (auto pending = broker.queryPendingPathInfo(path)) {
            callback(std::make_shared<const ValidPathInfo>(std::move(*pending)));
            return;
        }
        LocalStore::queryPathInfoUncached(path, std::move(callback));
    } catch (...) {
        callback.rethrow();
    }
}

void WriteBackLocalStore::queryReferrers(const StorePath & path, StorePathSet & referrers)
{
    auto pending = broker.snapshotPendingReferrers(path);
    LocalStore::queryReferrers(path, referrers);
    referrers.insert(pending.begin(), pending.end());
}

StorePathSet WriteBackLocalStore::queryValidDerivers(const StorePath & path)
{
    auto pending = broker.queryPendingValidDerivers(path);
    auto result = LocalStore::queryValidDerivers(path);
    result.insert(pending.begin(), pending.end());
    return result;
}

std::map<std::string, std::optional<StorePath>>
WriteBackLocalStore::queryStaticPartialDerivationOutputMap(const StorePath & path)
{
    if (auto pending = broker.queryPendingDerivationOutputs(path)) {
        std::map<std::string, std::optional<StorePath>> result;
        for (auto & [name, output] : *pending)
            result.emplace(std::move(name), std::move(output));
        return result;
    }
    return LocalStore::queryStaticPartialDerivationOutputMap(path);
}

std::optional<StorePath> WriteBackLocalStore::queryPathFromHashPart(const std::string & hashPart)
{
    auto pending = broker.queryPendingHashPart(hashPart);
    auto durable = LocalStore::queryPathFromHashPart(hashPart);
    if (!pending)
        return durable;
    if (!durable)
        return pending;
    return *pending < *durable ? pending : durable;
}

void WriteBackLocalStore::queryRealisationUncached(
    const DrvOutput & id, Callback<std::shared_ptr<const UnkeyedRealisation>> callback) noexcept
{
    try {
        if (auto pending = broker.queryPendingRealisation(id)) {
            callback(std::make_shared<const UnkeyedRealisation>(std::move(*pending)));
            return;
        }
        LocalStore::queryRealisationUncached(id, std::move(callback));
    } catch (...) {
        callback.rethrow();
    }
}

void WriteBackLocalStore::registerValidPaths(const ValidPathInfos & infos)
{
    if (inMaintenance())
        LocalStore::registerValidPaths(infos);
    else
        broker.acceptPathRegistrationGroup(infos);
}

void WriteBackLocalStore::registerDrvOutputUnchecked(const Realisation & info)
{
    experimentalFeatureSettings.require(Xp::CaDerivations);
    if (inMaintenance())
        LocalStore::registerDrvOutputUnchecked(info);
    else
        broker.acceptRealisationBatch(std::span{&info, 1});
}

void WriteBackLocalStore::addSignatures(const StorePath & path, const std::set<Signature> & signatures)
{
    if (inMaintenance())
        LocalStore::addSignatures(path, signatures);
    else
        broker.addSignatures(path, signatures);
}

bool WriteBackLocalStore::inMaintenance() const
{
    return std::find(maintenanceStores.begin(), maintenanceStores.end(), this) != maintenanceStores.end();
}

void WriteBackLocalStore::runMaintenance(MaintenanceKind kind, const std::function<void()> & action)
{
    std::lock_guard lock{maintenanceMutex};
    if (inMaintenance()) {
        action();
        return;
    }

    auto token = broker.beginMaintenance(kind);
    bool writesEnabled = false;
    try {
        setBrokerClientMaintenanceWrites(true);
        writesEnabled = true;
        maintenanceStores.push_back(this);
        try {
            action();
        } catch (...) {
            maintenanceStores.pop_back();
            throw;
        }
        maintenanceStores.pop_back();
        setBrokerClientMaintenanceWrites(false);
        writesEnabled = false;
        broker.endMaintenance(token);
    } catch (...) {
        if (writesEnabled) {
            try {
                setBrokerClientMaintenanceWrites(false);
            } catch (...) {
            }
        }
        try {
            broker.endMaintenance(token);
        } catch (...) {
        }
        throw;
    }
}

void WriteBackLocalStore::collectGarbage(const GCOptions & options, GCResults & results)
{
    runMaintenance(MaintenanceKind::GarbageCollect, [&] { LocalStore::collectGarbage(options, results); });
}

void WriteBackLocalStore::deleteBuildTraces(const std::set<DrvOutput> & keys)
{
    runMaintenance(MaintenanceKind::DeleteBuildTrace, [&] { LocalStore::deleteBuildTraces(keys); });
}

bool WriteBackLocalStore::verifyStore(bool checkContents, RepairFlag repair)
{
    bool result = false;
    runMaintenance(MaintenanceKind::VerifyStore, [&] { result = LocalStore::verifyStore(checkContents, repair); });
    return result;
}

static RegisterStoreImplementation<WriteBackLocalStore::Config> regWriteBackLocalStore;

} // namespace nix
