#include <atomic>
#include <chrono>
#include <future>
#include <semaphore>
#include <thread>

#include <gtest/gtest.h>
#include <sqlite3.h>

#include "nix/store/local-store.hh"
#include "nix/store/registration-broker-database.hh"
#include "nix/store/store-open.hh"
#include "nix/store/tests/libstore.hh"
#include "nix/util/file-system.hh"
#include "nix/util/hash.hh"

namespace nix {
namespace {

using namespace std::chrono_literals;

class TemporaryBrokerStore
{
public:
    std::filesystem::path root = createTempDir();
    AutoDelete deleteRoot{root, true};
    ref<LocalStore> ordinary;

    TemporaryBrokerStore()
        : ordinary(openStore(fmt("local?root=%s", root.string())).cast<LocalStore>())
    {
    }

    RegistrationBrokerDatabase database(size_t readers = 2)
    {
        return RegistrationBrokerDatabase{ordinary->config, readers};
    }
};

ValidPathInfo pathInfo(const LocalStore & store, std::string_view name)
{
    return ValidPathInfo{
        StorePath::random(std::string{name}),
        UnkeyedValidPathInfo(store, hashString(HashAlgorithm::SHA256, name)),
    };
}

Signature signature(std::string keyName, size_t size = 64)
{
    return {.keyName = std::move(keyName), .sig = std::string(size, '\0')};
}

template<typename Predicate>
bool waitUntil(Predicate predicate, std::chrono::milliseconds timeout = 5s)
{
    auto deadline = std::chrono::steady_clock::now() + timeout;
    while (!predicate() && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(1ms);
    return predicate();
}

} // namespace

TEST(RegistrationBrokerDatabase, one_writer_coalesces_several_groups_and_live_readers_see_the_commit)
{
    TemporaryBrokerStore temporary;
    auto database = temporary.database(3);
    RegistrationBrokerLimits limits;
    limits.flushDelay = 1h;
    RegistrationBrokerState state{101, temporary.ordinary->storeDir, limits};

    std::vector<ValidPathInfo> infos;
    for (size_t n = 0; n != 3; ++n) {
        infos.push_back(pathInfo(*temporary.ordinary, "coalesced-" + std::to_string(n)));
        state.acceptPathRegistrationGroup({{infos.back().path, infos.back()}}, database);
    }

    std::atomic<uint64_t> selectedBatches{0};
    std::atomic<uint64_t> selectedCommands{0};
    RegistrationBrokerFlusherTestHooks hooks;
    hooks.afterSelectionBeforeBegin = [&](const FlushBatch & batch) {
        ++selectedBatches;
        selectedCommands += batch.commands.size();
    };
    RegistrationBrokerFlusher flusher{state, database, {}, hooks};
    state.barrier(3);

    auto stats = state.getStats();
    EXPECT_EQ(selectedBatches, 1);
    EXPECT_EQ(selectedCommands, 3);
    EXPECT_EQ(stats.acceptedCommands, 3);
    EXPECT_EQ(stats.acceptedPathOperations, 3);
    EXPECT_EQ(stats.committedTransactions, 1);
    EXPECT_EQ(stats.committedCommands, 3);
    EXPECT_EQ(stats.committedPathOperations, 3);
    EXPECT_GT(stats.committedBytes, 0);
    EXPECT_GT(stats.maxTransactionBytes, 0);
    EXPECT_EQ(stats.lastAcceptedSequence, 3);
    EXPECT_EQ(stats.lastFlushedSequence, 3);
    EXPECT_EQ(stats.pendingBytes, 0);
    EXPECT_GT(stats.maxPendingBytes, 0);
    EXPECT_GT(stats.totalDurabilityLatencyMicroseconds, 0);
    EXPECT_EQ(stats.barrierCount, 1);
    for (const auto & info : infos) {
        EXPECT_TRUE(temporary.ordinary->isValidPath(info.path));
        EXPECT_TRUE(database.queryPathInfo(info.path));
    }
}

TEST(RegistrationBrokerDatabase, rejects_invalid_reader_and_retry_configuration)
{
    TemporaryBrokerStore temporary;
    EXPECT_THROW(RegistrationBrokerDatabase(temporary.ordinary->config, 0), Error);

    auto database = temporary.database();
    RegistrationBrokerState state{114, temporary.ordinary->storeDir, {}};
    RegistrationBrokerFlusherConfig config;
    config.retryInitialDelay = 0ms;
    EXPECT_THROW(RegistrationBrokerFlusher(state, database, config), Error);
    config.retryInitialDelay = 2ms;
    config.retryMaxDelay = 1ms;
    EXPECT_THROW(RegistrationBrokerFlusher(state, database, config), Error);
}

TEST(RegistrationBrokerFlusher, maintenance_wakes_the_writer_and_records_the_completed_lease)
{
    TemporaryBrokerStore temporary;
    auto database = temporary.database();
    RegistrationBrokerLimits limits;
    limits.flushDelay = 1h;
    RegistrationBrokerState state{111, temporary.ordinary->storeDir, limits};
    auto info = pathInfo(*temporary.ordinary, "maintenance-drain");
    state.acceptPathRegistrationGroup({{info.path, info}}, database);
    RegistrationBrokerFlusher flusher{state, database};

    auto token = state.beginMaintenance();
    auto stats = state.getStats();
    EXPECT_EQ(stats.lastFlushedSequence, 1);
    EXPECT_EQ(stats.pendingCommands, 0);
    EXPECT_EQ(stats.committedTransactions, 1);
    EXPECT_EQ(stats.maintenanceCount, 1);
    state.endMaintenance(token);
}

TEST(RegistrationBrokerFlusher, a_late_command_failure_rolls_back_the_complete_selected_prefix)
{
    TemporaryBrokerStore temporary;
    auto database = temporary.database();
    auto signatureTarget = pathInfo(*temporary.ordinary, "rollback-signature-target");
    temporary.ordinary->registerValidPath(signatureTarget);
    RegistrationBrokerLimits limits;
    limits.flushDelay = 1h;
    RegistrationBrokerState state{113, temporary.ordinary->storeDir, limits};
    auto inserted = pathInfo(*temporary.ordinary, "rolled-back-prefix");
    state.acceptPathRegistrationGroup({{inserted.path, inserted}}, database);
    state.addSignatures(signatureTarget.path, {signature("becomes-stale")}, database);

    SQLite mutation{
        temporary.ordinary->dbDir / "db.sqlite", {.mode = SQLiteOpenMode::NoCreate, .useWAL = settings.useSQLiteWAL}};
    SQLiteStmt deleteTarget{mutation, "delete from ValidPaths where path = ?"};
    deleteTarget.use().apply(temporary.ordinary->printStorePath(signatureTarget.path)).exec();

    RegistrationBrokerFlusher flusher{state, database};
    EXPECT_THROW(state.barrier(2), Error);
    EXPECT_TRUE(state.getStats().fatal);
    EXPECT_EQ(state.getStats().lastFlushedSequence, 0);
    EXPECT_EQ(state.getStats().pendingCommands, 2);
    EXPECT_FALSE(temporary.ordinary->isValidPath(inserted.path));
    EXPECT_TRUE(state.queryPendingValidity(inserted.path));
}

TEST(RegistrationBrokerFlusher, preserves_groups_and_commits_an_oversized_oldest_group_alone)
{
    TemporaryBrokerStore temporary;
    auto database = temporary.database();
    RegistrationBrokerLimits limits;
    limits.flushDelay = 1h;
    limits.transactionPaths = 2;
    RegistrationBrokerState state{102, temporary.ordinary->storeDir, limits};

    ValidPathInfos oversized;
    for (size_t n = 0; n != 3; ++n) {
        auto info = pathInfo(*temporary.ordinary, "oversized-" + std::to_string(n));
        oversized.emplace(info.path, std::move(info));
    }
    auto later = pathInfo(*temporary.ordinary, "after-oversized");
    state.acceptPathRegistrationGroup(std::move(oversized), database);
    state.acceptPathRegistrationGroup({{later.path, later}}, database);

    RegistrationBrokerFlusher flusher{state, database};
    state.barrier(2);

    auto stats = state.getStats();
    EXPECT_EQ(stats.committedTransactions, 2);
    EXPECT_EQ(stats.committedCommands, 2);
    EXPECT_EQ(stats.committedPathOperations, 4);
    EXPECT_EQ(stats.maxTransactionPathOperations, 3);
    EXPECT_TRUE(temporary.ordinary->isValidPath(later.path));
}

TEST(RegistrationBrokerFlusher, applies_path_and_byte_transaction_limits_as_soft_prefix_limits)
{
    TemporaryBrokerStore temporary;
    auto database = temporary.database();
    RegistrationBrokerLimits limits;
    limits.flushDelay = 1h;
    limits.transactionPaths = 2;
    RegistrationBrokerState state{103, temporary.ordinary->storeDir, limits};

    for (size_t n = 0; n != 5; ++n) {
        auto info = pathInfo(*temporary.ordinary, "path-limited-" + std::to_string(n));
        state.acceptPathRegistrationGroup({{info.path, info}}, database);
    }
    RegistrationBrokerFlusher flusher{state, database};
    state.barrier(5);
    EXPECT_EQ(state.getStats().committedTransactions, 3);
    EXPECT_EQ(state.getStats().maxTransactionPathOperations, 2);

    auto durable = pathInfo(*temporary.ordinary, "byte-limited");
    temporary.ordinary->registerValidPath(durable);
    RegistrationBrokerLimits byteLimits;
    byteLimits.flushDelay = 1h;
    byteLimits.transactionBytes = 180;
    RegistrationBrokerState byteState{104, temporary.ordinary->storeDir, byteLimits};
    byteState.addSignatures(durable.path, {signature("first", 80)}, database);
    byteState.addSignatures(durable.path, {signature("second", 80)}, database);
    RegistrationBrokerFlusher byteFlusher{byteState, database};
    byteState.barrier(2);
    EXPECT_EQ(byteState.getStats().committedTransactions, 2);
}

TEST(RegistrationBrokerFlusher, flushes_when_the_oldest_command_reaches_its_delay)
{
    TemporaryBrokerStore temporary;
    auto database = temporary.database();
    RegistrationBrokerLimits limits;
    limits.flushDelay = 30ms;
    limits.flushPaths = 100;
    limits.flushBytes = 1ULL << 20;
    RegistrationBrokerState state{105, temporary.ordinary->storeDir, limits};
    std::binary_semaphore ready{0};
    RegistrationBrokerFlusherTestHooks hooks;
    hooks.afterAdmissionBeforeSelection = [&] { ready.release(); };
    RegistrationBrokerFlusher flusher{state, database, {}, hooks};

    auto acceptedAt = std::chrono::steady_clock::now();
    auto info = pathInfo(*temporary.ordinary, "delayed");
    state.acceptPathRegistrationGroup({{info.path, info}}, database);
    ready.acquire();

    EXPECT_GE(std::chrono::steady_clock::now() - acceptedAt, 20ms);
    state.barrier(1);
    EXPECT_TRUE(temporary.ordinary->isValidPath(info.path));
}

TEST(RegistrationBrokerFlusher, deterministic_gates_cover_selection_and_commit_eviction_boundaries)
{
    TemporaryBrokerStore temporary;
    auto database = temporary.database();
    RegistrationBrokerLimits limits;
    limits.flushPaths = 1;
    RegistrationBrokerState state{106, temporary.ordinary->storeDir, limits};
    std::binary_semaphore beforeSelection{0};
    std::binary_semaphore releaseSelection{0};
    std::binary_semaphore afterCommit{0};
    std::binary_semaphore releaseEviction{0};
    std::atomic_flag selectionGateUsed;
    RegistrationBrokerFlusherTestHooks hooks;
    hooks.afterAdmissionBeforeSelection = [&] {
        if (!selectionGateUsed.test_and_set()) {
            beforeSelection.release();
            releaseSelection.acquire();
        }
    };
    hooks.afterCommitBeforeEviction = [&](const FlushBatch &) {
        afterCommit.release();
        releaseEviction.acquire();
    };
    RegistrationBrokerFlusher flusher{state, database, {}, hooks};

    auto info = pathInfo(*temporary.ordinary, "gated");
    state.acceptPathRegistrationGroup({{info.path, info}}, database);
    beforeSelection.acquire();
    EXPECT_EQ(state.getStats().lastFlushedSequence, 0);
    EXPECT_TRUE(state.queryPendingValidity(info.path));
    releaseSelection.release();

    afterCommit.acquire();
    auto evictionGateOpened = std::chrono::steady_clock::now();
    EXPECT_TRUE(temporary.ordinary->isValidPath(info.path));
    EXPECT_TRUE(state.queryPendingValidity(info.path));
    EXPECT_EQ(state.getStats().pendingCommands, 1);
    std::this_thread::sleep_for(50ms);
    auto evictionGateMicros =
        std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - evictionGateOpened)
            .count();
    releaseEviction.release();
    state.barrier(1);
    EXPECT_FALSE(state.queryPendingValidity(info.path));
    EXPECT_LT(state.getStats().maxDurabilityLatencyMicroseconds, evictionGateMicros);
}

TEST(RegistrationBrokerFlusher, retains_a_busy_selected_prefix_while_accepting_and_querying_later_commands)
{
    TemporaryBrokerStore temporary;
    auto database = temporary.database();
    SQLite blocker{
        temporary.ordinary->dbDir / "db.sqlite", {.mode = SQLiteOpenMode::NoCreate, .useWAL = settings.useSQLiteWAL}};
    ASSERT_EQ(sqlite3_busy_timeout(blocker, 0), SQLITE_OK);
    blocker.exec("begin immediate");

    RegistrationBrokerLimits limits;
    limits.flushPaths = 1;
    limits.transactionPaths = 1;
    RegistrationBrokerState state{107, temporary.ordinary->storeDir, limits};
    std::binary_semaphore selected{0};
    std::atomic<uint64_t> selectedPrefixes{0};
    RegistrationBrokerFlusherTestHooks hooks;
    hooks.afterSelectionBeforeBegin = [&](const FlushBatch &) {
        ++selectedPrefixes;
        selected.release();
    };
    RegistrationBrokerFlusherConfig config;
    config.retryInitialDelay = 1ms;
    config.retryMaxDelay = 4ms;
    RegistrationBrokerFlusher flusher{state, database, config, hooks};

    auto first = pathInfo(*temporary.ordinary, "busy-first");
    state.acceptPathRegistrationGroup({{first.path, first}}, database);
    selected.acquire();
    ASSERT_TRUE(waitUntil([&] { return state.getStats().busyRetryCount != 0; }));

    auto second = pathInfo(*temporary.ordinary, "busy-second");
    state.acceptPathRegistrationGroup({{second.path, second}}, database);
    EXPECT_TRUE(state.queryPendingValidity(first.path));
    EXPECT_TRUE(state.queryPendingValidity(second.path));
    EXPECT_EQ(state.getStats().lastFlushedSequence, 0);
    EXPECT_EQ(state.getStats().pendingCommands, 2);
    EXPECT_EQ(selectedPrefixes, 1);

    blocker.exec("rollback");
    state.barrier(2);
    EXPECT_TRUE(temporary.ordinary->isValidPath(first.path));
    EXPECT_TRUE(temporary.ordinary->isValidPath(second.path));
    EXPECT_GE(state.getStats().busyRetryCount, 1);
    EXPECT_GT(state.getStats().busyRetryDelayMilliseconds, 0);
}

TEST(RegistrationBrokerFlusher, exponential_retry_delay_is_capped)
{
    TemporaryBrokerStore temporary;
    auto database = temporary.database();
    RegistrationBrokerLimits limits;
    limits.flushPaths = 1;
    RegistrationBrokerState state{108, temporary.ordinary->storeDir, limits};
    std::mutex delaysMutex;
    std::vector<std::chrono::milliseconds> delays;
    RegistrationBrokerFlusherTestHooks hooks;
    hooks.injectCommitFailure = [](uint64_t attempt) {
        return attempt <= 4 ? RegistrationBrokerInjectedCommitFailure::Busy
                            : RegistrationBrokerInjectedCommitFailure::None;
    };
    hooks.beforeRetryDelay = [&](std::chrono::milliseconds delay) {
        std::lock_guard lock{delaysMutex};
        delays.push_back(delay);
    };
    RegistrationBrokerFlusherConfig config;
    config.retryInitialDelay = 1ms;
    config.retryMaxDelay = 4ms;
    RegistrationBrokerFlusher flusher{state, database, config, hooks};

    auto info = pathInfo(*temporary.ordinary, "retry-cap");
    state.acceptPathRegistrationGroup({{info.path, info}}, database);
    state.barrier(1);

    std::lock_guard lock{delaysMutex};
    EXPECT_EQ(delays, (std::vector{1ms, 2ms, 4ms, 4ms}));
    EXPECT_EQ(state.getStats().busyRetryCount, 4);
    EXPECT_EQ(state.getStats().busyRetryDelayMilliseconds, 11);
    EXPECT_EQ(state.getStats().committedTransactions, 1);
}

TEST(RegistrationBrokerFlusher, retries_sqlite_locked_without_losing_the_selected_prefix)
{
    struct SharedCacheScope
    {
        SharedCacheScope()
        {
            if (sqlite3_enable_shared_cache(1) != SQLITE_OK)
                throw Error("enabling SQLite shared cache for test");
        }

        ~SharedCacheScope()
        {
            sqlite3_enable_shared_cache(0);
        }
    } sharedCache;

    TemporaryBrokerStore temporary;
    auto database = temporary.database();
    SQLite blocker{
        temporary.ordinary->dbDir / "db.sqlite", {.mode = SQLiteOpenMode::NoCreate, .useWAL = settings.useSQLiteWAL}};
    blocker.exec("begin");
    SQLiteStmt holdTableLock{blocker, "select path from ValidPaths"};
    auto heldQuery = holdTableLock.use();
    (void) heldQuery.next();

    RegistrationBrokerLimits limits;
    limits.flushPaths = 1;
    RegistrationBrokerState state{110, temporary.ordinary->storeDir, limits};
    RegistrationBrokerFlusherConfig config;
    config.retryInitialDelay = 1ms;
    config.retryMaxDelay = 4ms;
    std::atomic<uint64_t> selectedPrefixes{0};
    RegistrationBrokerFlusherTestHooks hooks;
    hooks.afterSelectionBeforeBegin = [&](const FlushBatch &) { ++selectedPrefixes; };
    RegistrationBrokerFlusher flusher{state, database, config, hooks};

    auto info = pathInfo(*temporary.ordinary, "sqlite-locked");
    state.acceptPathRegistrationGroup({{info.path, info}}, database);
    ASSERT_TRUE(waitUntil([&] {
        auto stats = state.getStats();
        return stats.busyRetryCount != 0 || stats.fatal;
    }));
    EXPECT_FALSE(state.getStats().fatal);
    EXPECT_GT(state.getStats().busyRetryCount, 0);
    EXPECT_EQ(selectedPrefixes, 1);

    blocker.exec("rollback");
    state.barrier(1);
    EXPECT_TRUE(temporary.ordinary->isValidPath(info.path));
}

TEST(RegistrationBrokerFlusher, shutdown_interrupts_retry_wait_and_joins_the_only_writer)
{
    TemporaryBrokerStore temporary;
    auto database = temporary.database();
    RegistrationBrokerLimits limits;
    limits.flushPaths = 1;
    RegistrationBrokerState state{112, temporary.ordinary->storeDir, limits};
    RegistrationBrokerFlusherTestHooks hooks;
    hooks.injectCommitFailure = [](uint64_t) { return RegistrationBrokerInjectedCommitFailure::Busy; };
    RegistrationBrokerFlusherConfig config;
    config.retryInitialDelay = 1h;
    config.retryMaxDelay = 1h;
    auto flusher = std::make_unique<RegistrationBrokerFlusher>(state, database, config, hooks);

    auto info = pathInfo(*temporary.ordinary, "shutdown-retry");
    state.acceptPathRegistrationGroup({{info.path, info}}, database);
    ASSERT_TRUE(waitUntil([&] { return state.getStats().busyRetryCount != 0; }));

    auto shutdownStarted = std::chrono::steady_clock::now();
    flusher.reset();
    EXPECT_LT(std::chrono::steady_clock::now() - shutdownStarted, 100ms);
    EXPECT_FALSE(state.getStats().fatal);
    EXPECT_EQ(state.getStats().lastFlushedSequence, 0);
    EXPECT_EQ(state.getStats().pendingCommands, 1);
    EXPECT_TRUE(state.queryPendingValidity(info.path));
}

TEST(RegistrationBrokerFlusher, permanent_writer_failure_is_fatal_and_never_evicts_uncommitted_work)
{
    TemporaryBrokerStore temporary;
    auto database = temporary.database();
    RegistrationBrokerLimits limits;
    limits.flushPaths = 1;
    RegistrationBrokerState state{109, temporary.ordinary->storeDir, limits};
    RegistrationBrokerFlusherTestHooks hooks;
    hooks.injectCommitFailure = [](uint64_t) { return RegistrationBrokerInjectedCommitFailure::Permanent; };
    RegistrationBrokerFlusher flusher{state, database, {}, hooks};

    auto info = pathInfo(*temporary.ordinary, "permanent-failure");
    state.acceptPathRegistrationGroup({{info.path, info}}, database);
    EXPECT_THROW(state.barrier(1), Error);

    auto stats = state.getStats();
    EXPECT_TRUE(stats.fatal);
    EXPECT_EQ(stats.lastFlushedSequence, 0);
    EXPECT_EQ(stats.pendingCommands, 1);
    EXPECT_TRUE(state.queryPendingValidity(info.path));
    EXPECT_FALSE(temporary.ordinary->isValidPath(info.path));
    auto later = pathInfo(*temporary.ordinary, "rejected-after-fatal");
    EXPECT_THROW(state.acceptPathRegistrationGroup({{later.path, later}}, database), Error);
}

} // namespace nix
