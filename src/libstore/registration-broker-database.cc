#include "nix/store/registration-broker-database.hh"

#include <algorithm>

#include <sqlite3.h>

#include "nix/store/sqlite.hh"

namespace nix {

RegistrationBrokerDatabase::RegistrationBrokerDatabase(ref<const LocalStoreConfig> config, size_t readerConnections)
    : config{config}
    , writer{new LocalStore(config, LocalStoreDatabaseAccess::BrokerWriter)}
    , readers{readerConnections, [config] {
                  return ref<LocalStore>{new LocalStore(config, LocalStoreDatabaseAccess::BrokerReader)};
              }}
{
    if (readerConnections == 0)
        throw Error("registration broker reader connection count must be non-zero");
}

std::optional<ValidPathInfo> RegistrationBrokerDatabase::queryPathInfo(const StorePath & path)
{
    auto reader = readers.get();
    return reader->queryPathInfoForRegistrationBroker(path);
}

bool RegistrationBrokerDatabase::isValidPath(const StorePath & path)
{
    auto reader = readers.get();
    return reader->isValidPathForRegistrationBroker(path);
}

std::optional<UnkeyedRealisation> RegistrationBrokerDatabase::queryRealisation(const DrvOutput & id)
{
    auto reader = readers.get();
    return reader->queryRealisationForRegistrationBroker(id);
}

PreparedDerivationOutputs RegistrationBrokerDatabase::prepareDerivationOutputs(const ValidPathInfo & info)
{
    auto reader = readers.get();
    return reader->prepareDerivationOutputsForRegistrationBroker(info);
}

void RegistrationBrokerDatabase::commit(std::span<const PreparedRegistrationCommand> commands)
{
    writer->commitPreparedRegistrationCommandsOnce(commands);
}

RegistrationBrokerFlusher::RegistrationBrokerFlusher(
    RegistrationBrokerState & state,
    RegistrationBrokerDatabase & database,
    RegistrationBrokerFlusherConfig config,
    RegistrationBrokerFlusherTestHooks testHooks)
    : state{state}
    , database{database}
    , config{config}
    , testHooks{std::move(testHooks)}
{
    if (config.retryInitialDelay.count() <= 0)
        throw Error("registration broker initial retry delay must be positive");
    if (config.retryMaxDelay < config.retryInitialDelay)
        throw Error("registration broker maximum retry delay must not be smaller than its initial delay");
    writerThread = std::jthread{[this](std::stop_token stopToken) { run(stopToken); }};
}

RegistrationBrokerFlusher::~RegistrationBrokerFlusher()
{
    writerThread.request_stop();
    if (testHooks.afterStopRequested)
        testHooks.afterStopRequested();
    state.notifyFlushWaiters();
    retryChanged.notify_all();
    if (writerThread.joinable())
        writerThread.join();
    state.abortFlusher(
        std::make_exception_ptr(Error("registration broker flusher stopped while registration work was pending")));
}

bool RegistrationBrokerFlusher::waitForRetry(std::stop_token stopToken, std::chrono::milliseconds delay)
{
    std::unique_lock lock{retryMutex};
    retryChanged.wait_for(lock, stopToken, delay, [] { return false; });
    return !stopToken.stop_requested();
}

void RegistrationBrokerFlusher::run(std::stop_token stopToken) noexcept
{
    try {
        while (state.waitForFlushRequest(stopToken)) {
            if (testHooks.afterAdmissionBeforeSelection)
                testHooks.afterAdmissionBeforeSelection();

            auto batch = state.selectFlushBatch(false);
            if (batch.empty())
                continue;
            if (testHooks.afterSelectionBeforeBegin)
                testHooks.afterSelectionBeforeBegin(batch);

            auto retryDelay = config.retryInitialDelay;
            uint64_t attempt = 1;
            while (!stopToken.stop_requested()) {
                auto retry = [&] {
                    state.recordBusyRetry();
                    if (testHooks.beforeRetryDelay)
                        testHooks.beforeRetryDelay(retryDelay);
                    auto waitStarted = std::chrono::steady_clock::now();
                    auto keepRetrying = waitForRetry(stopToken, retryDelay);
                    state.recordBusyRetryDelay(
                        std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - waitStarted));
                    if (!keepRetrying)
                        return false;
                    if (retryDelay < config.retryMaxDelay) {
                        auto remaining = config.retryMaxDelay - retryDelay;
                        retryDelay += std::min(retryDelay, remaining);
                    }
                    ++attempt;
                    return true;
                };

                try {
                    auto injectedFailure = testHooks.injectCommitFailure
                                               ? testHooks.injectCommitFailure(attempt)
                                               : RegistrationBrokerInjectedCommitFailure::None;
                    if (injectedFailure == RegistrationBrokerInjectedCommitFailure::Busy) {
                        if (!retry())
                            return;
                        continue;
                    }
                    if (injectedFailure == RegistrationBrokerInjectedCommitFailure::Permanent)
                        throw Error("injected permanent registration broker writer failure");

                    database.commit(batch.commands);
                    auto durableAt = std::chrono::steady_clock::now();
                    if (testHooks.afterCommitBeforeEviction)
                        testHooks.afterCommitBeforeEviction(batch);
                    state.completeFlush(batch.through, durableAt);
                    auto stats = state.getStats();
                    debug(
                        "registration broker epoch %d committed through sequence %d",
                        stats.epoch,
                        stats.lastFlushedSequence);
                    break;
                } catch (SQLiteBusy &) {
                    if (!retry())
                        return;
                } catch (SQLiteError & error) {
                    if (error.sqliteCode() != SQLITE_LOCKED)
                        throw;
                    if (!retry())
                        return;
                }
            }
        }
    } catch (...) {
        state.fail(std::current_exception());
    }
}

} // namespace nix
