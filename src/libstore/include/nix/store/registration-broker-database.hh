#pragma once
///@file

#include <chrono>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <thread>

#include "nix/store/local-store.hh"
#include "nix/store/registration-broker-state.hh"
#include "nix/util/pool.hh"

namespace nix {

class RegistrationBrokerDatabase : public RegistrationBrokerAdmissionSource
{
    ref<const LocalStoreConfig> config;
    ref<LocalStore> writer;
    Pool<LocalStore> readers;

    void commit(std::span<const PreparedRegistrationCommand> commands);

    friend class RegistrationBrokerFlusher;

public:
    RegistrationBrokerDatabase(ref<const LocalStoreConfig> config, size_t readerConnections);

    RegistrationBrokerDatabase(const RegistrationBrokerDatabase &) = delete;
    RegistrationBrokerDatabase & operator=(const RegistrationBrokerDatabase &) = delete;

    std::optional<ValidPathInfo> queryPathInfo(const StorePath &) override;
    bool isValidPath(const StorePath &) override;
    std::optional<UnkeyedRealisation> queryRealisation(const DrvOutput &) override;
    PreparedDerivationOutputs prepareDerivationOutputs(const ValidPathInfo &) override;
};

struct RegistrationBrokerFlusherConfig
{
    std::chrono::milliseconds retryInitialDelay{1};
    std::chrono::milliseconds retryMaxDelay{1000};
};

enum class RegistrationBrokerInjectedCommitFailure {
    None,
    Busy,
    Permanent,
};

/** Constructor-scoped synchronization and failure injection for tests. */
struct RegistrationBrokerFlusherTestHooks
{
    std::function<void()> afterAdmissionBeforeSelection;
    std::function<void(const FlushBatch &)> afterSelectionBeforeBegin;
    std::function<void(const FlushBatch &)> afterCommitBeforeEviction;
    std::function<RegistrationBrokerInjectedCommitFailure(uint64_t attempt)> injectCommitFailure;
    std::function<void(std::chrono::milliseconds)> beforeRetryDelay;
    std::function<void()> afterStopRequested;
};

class RegistrationBrokerFlusher
{
    RegistrationBrokerState & state;
    RegistrationBrokerDatabase & database;
    RegistrationBrokerFlusherConfig config;
    RegistrationBrokerFlusherTestHooks testHooks;
    std::mutex retryMutex;
    std::condition_variable_any retryChanged;
    std::jthread writerThread;

    void run(std::stop_token stopToken) noexcept;
    bool waitForRetry(std::stop_token stopToken, std::chrono::milliseconds delay);

public:
    RegistrationBrokerFlusher(
        RegistrationBrokerState & state,
        RegistrationBrokerDatabase & database,
        RegistrationBrokerFlusherConfig config = {},
        RegistrationBrokerFlusherTestHooks testHooks = {});
    ~RegistrationBrokerFlusher();

    RegistrationBrokerFlusher(const RegistrationBrokerFlusher &) = delete;
    RegistrationBrokerFlusher & operator=(const RegistrationBrokerFlusher &) = delete;
};

} // namespace nix
