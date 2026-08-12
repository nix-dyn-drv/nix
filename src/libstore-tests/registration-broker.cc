#include <sys/stat.h>
#include <unistd.h>

#include <fcntl.h>
#include <condition_variable>
#include <semaphore>

#include <gtest/gtest.h>

#include "nix/store/local-store.hh"
#include "nix/store/registration-broker-client.hh"
#include "nix/store/registration-broker.hh"
#include "nix/store/store-open.hh"
#include "nix/store/write-back-local-store.hh"
#include "nix/store/tests/libstore.hh"
#include "nix/util/file-system.hh"
#include "nix/util/hash.hh"
#include "nix/util/unix-domain-socket.hh"

namespace nix {
namespace {

class RegistrationBrokerIPCTest : public ::testing::Test
{
protected:
    EnableExperimentalFeature caDerivations{"ca-derivations"};
    EnableExperimentalFeature writeBackStore{"write-back-store"};
    std::filesystem::path root = createTempDir();
    AutoDelete deleteRoot{root, true};
    ref<LocalStore> ordinary = openStore(fmt("local?root=%s", root.string())).cast<LocalStore>();

    RegistrationBrokerEndpoint endpoint() const
    {
        return {
            .socketPath = (root / "run" / "registration-broker" / "socket").string(),
            .cookie = "test-cookie-with-unguessable-shape",
            .epoch = 701,
        };
    }

    ValidPathInfo pathInfo(std::string_view name) const
    {
        return ValidPathInfo{
            StorePath::random(std::string{name}),
            UnkeyedValidPathInfo(*ordinary, hashString(HashAlgorithm::SHA256, name)),
        };
    }

    Signature signature(std::string keyName, char byte = 's') const
    {
        return {.keyName = std::move(keyName), .sig = std::string(64, byte)};
    }

    RegistrationBrokerErrorResponse
    rejectedHandshake(const RegistrationBrokerEndpoint & ep, RegistrationBrokerHandshake handshake) const
    {
        auto socket = connect(ep.socketPath);
        FdSink sink{socket.get()};
        FdSource source{socket.get()};
        writeRegistrationBrokerFrame(sink, makeRegistrationBrokerRequest(*ordinary->config, 1, handshake));
        sink.flush();
        auto frame = readRegistrationBrokerFrame(source);
        EXPECT_EQ(frame.requestId, 1);
        EXPECT_EQ(frame.operation, RegistrationBrokerOp::Handshake);
        return std::get<RegistrationBrokerErrorResponse>(readRegistrationBrokerResponse(*ordinary->config, frame));
    }
};

TEST_F(RegistrationBrokerIPCTest, accepted_path_is_immediately_visible_to_the_registering_write_back_store)
{
    auto ep = endpoint();
    RegistrationBrokerLimits limits;
    limits.flushDelay = std::chrono::hours{1};
    RegistrationBrokerServer server{ordinary->config, ep, limits};
    auto config = make_ref<WriteBackLocalStoreConfig>(
        StoreReference::Params{{"root", root.string()}, {"registration-flush-delay", "3600000"}});
    config->injectRegistrationBrokerEndpoint(ep);
    auto writeBack = make_ref<WriteBackLocalStore>(config);
    auto info = pathInfo("same-client");

    EXPECT_FALSE(writeBack->isValidPath(info.path));
    writeBack->registerValidPath(info);

    EXPECT_TRUE(writeBack->isValidPath(info.path));
    EXPECT_EQ(writeBack->queryPathInfo(info.path)->path, info.path);
}

TEST_F(RegistrationBrokerIPCTest, accepted_derivation_is_immediately_queryable_by_the_registering_write_back_store)
{
    auto ep = endpoint();
    RegistrationBrokerLimits limits;
    limits.flushDelay = std::chrono::hours{1};
    RegistrationBrokerServer server{ordinary->config, ep, limits};
    auto config = make_ref<WriteBackLocalStoreConfig>(
        StoreReference::Params{{"root", root.string()}, {"registration-flush-delay", "3600000"}});
    config->injectRegistrationBrokerEndpoint(ep);
    auto writeBack = make_ref<WriteBackLocalStore>(config);
    Derivation derivation{
        .name = "same-client-derivation",
        .outputs =
            {{"out",
              {.output = DerivationOutput{DerivationOutput::CAFloating{
                   .method = ContentAddressMethod::Raw::NixArchive,
                   .hashAlgo = HashAlgorithm::SHA256,
               }}}}},
        .platform = "x86_64-linux",
        .builder = "/bin/sh",
    };

    auto drvPath = writeBack->writeDerivation(derivation);

    EXPECT_TRUE(writeBack->isValidPath(drvPath));
    EXPECT_NO_THROW(writeBack->readDerivation(drvPath));
    EXPECT_NO_THROW(writeBack->queryPartialDerivationOutputMap(drvPath));
}

TEST_F(RegistrationBrokerIPCTest, authenticated_handshake_creates_private_socket_and_reports_epoch)
{
    auto ep = endpoint();
    RegistrationBrokerServer server{ordinary->config, ep};
    RegistrationBrokerClient client{ordinary->config, ep};

    EXPECT_EQ(client.getStats().epoch, 701);

    struct stat directoryStat{};
    struct stat socketStat{};
    ASSERT_EQ(::stat(std::filesystem::path(ep.socketPath).parent_path().c_str(), &directoryStat), 0);
    ASSERT_EQ(::stat(ep.socketPath.c_str(), &socketStat), 0);
    EXPECT_EQ(directoryStat.st_mode & 0777, 0700);
    EXPECT_EQ(socketStat.st_mode & 0777, 0600);
}

TEST_F(RegistrationBrokerIPCTest, accepted_path_is_visible_to_another_client_until_barrier_makes_it_durable)
{
    auto ep = endpoint();
    RegistrationBrokerLimits limits;
    limits.flushDelay = std::chrono::hours{1};
    RegistrationBrokerServer server{ordinary->config, ep, limits};
    RegistrationBrokerClient producer{ordinary->config, ep};
    RegistrationBrokerClient observer{ordinary->config, ep};
    auto info = pathInfo("cross-client");

    auto sequence = producer.acceptPathRegistrationGroup({{info.path, info}});
    auto absent = pathInfo("absent");

    ASSERT_TRUE(observer.queryPendingPathInfo(info.path));
    EXPECT_EQ(observer.queryPendingPathInfo(info.path)->path, info.path);
    EXPECT_EQ(observer.queryPendingValidity({info.path, absent.path}), StorePathSet{info.path});
    EXPECT_EQ(observer.snapshotPendingPaths().paths, StorePathSet{info.path});
    EXPECT_EQ(observer.queryPendingHashPart(info.path.hashPart()), std::optional{info.path});
    EXPECT_FALSE(ordinary->isValidPath(info.path));

    observer.barrier(sequence);
    EXPECT_TRUE(ordinary->isValidPath(info.path));
}

TEST_F(RegistrationBrokerIPCTest, remaining_mutations_and_pending_queries_share_one_epoch_view)
{
    auto ep = endpoint();
    RegistrationBrokerLimits limits;
    limits.flushDelay = std::chrono::hours{1};
    RegistrationBrokerServer server{ordinary->config, ep, limits};
    RegistrationBrokerClient producer{ordinary->config, ep};
    RegistrationBrokerClient observer{ordinary->config, ep};
    auto referenced = pathInfo("referenced");
    auto referrer = pathInfo("referrer");
    referrer.references.insert(referenced.path);

    producer.acceptPathRegistrationGroup({{referenced.path, referenced}, {referrer.path, referrer}});
    EXPECT_EQ(observer.snapshotPendingReferrers(referenced.path), StorePathSet{referrer.path});
    EXPECT_TRUE(observer.queryPendingValidDerivers(referenced.path).empty());
    EXPECT_FALSE(observer.queryPendingDerivationOutputs(referrer.path));

    auto sig = signature("test-key");
    producer.addSignatures(referrer.path, {sig});
    ASSERT_TRUE(observer.queryPendingPathInfo(referrer.path));
    EXPECT_TRUE(observer.queryPendingPathInfo(referrer.path)->sigs.contains(sig));

    DrvOutput id{StorePath::random("producer.drv"), "out"};
    Realisation realisation{UnkeyedRealisation{.outPath = referenced.path}, id};
    producer.acceptRealisationBatch(std::span{&realisation, 1});
    ASSERT_TRUE(observer.queryPendingRealisation(id));
    EXPECT_EQ(observer.queryPendingRealisation(id)->outPath, referenced.path);

    auto stats = observer.getStats();
    EXPECT_EQ(stats.epoch, ep.epoch);
    EXPECT_EQ(stats.acceptedCommands, 3);
    EXPECT_EQ(stats.lastAcceptedSequence, 3);
}

TEST_F(RegistrationBrokerIPCTest, admission_error_is_structured_and_connection_remains_usable)
{
    auto ep = endpoint();
    RegistrationBrokerServer server{ordinary->config, ep};
    RegistrationBrokerClient client{ordinary->config, ep, 1};

    EXPECT_THROW(client.acceptPathRegistrationGroup({}), Error);
    EXPECT_EQ(client.getStats().epoch, ep.epoch);
}

TEST_F(RegistrationBrokerIPCTest, handshake_rejects_each_mismatched_authenticated_field_with_a_structured_error)
{
    auto ep = endpoint();
    RegistrationBrokerServer server{ordinary->config, ep};
    RegistrationBrokerHandshake valid{
        .version = registrationBrokerProtocolVersion,
        .storeDir = ordinary->storeDir,
        .stateDir = ordinary->config->stateDir.get().string(),
        .cookie = ep.cookie,
        .epoch = ep.epoch,
    };

    auto wrongVersion = valid;
    wrongVersion.version++;
    EXPECT_NE(rejectedHandshake(ep, wrongVersion).status, 0);
    auto wrongStore = valid;
    wrongStore.storeDir += "-other";
    EXPECT_NE(rejectedHandshake(ep, wrongStore).status, 0);
    auto wrongState = valid;
    wrongState.stateDir += "-other";
    EXPECT_NE(rejectedHandshake(ep, wrongState).status, 0);
    auto wrongCookie = valid;
    wrongCookie.cookie += "-other";
    EXPECT_NE(rejectedHandshake(ep, wrongCookie).status, 0);
    auto wrongEpoch = valid;
    wrongEpoch.epoch++;
    EXPECT_NE(rejectedHandshake(ep, wrongEpoch).status, 0);

    RegistrationBrokerClient validClient{ordinary->config, ep};
    EXPECT_EQ(validClient.getStats().epoch, ep.epoch);
}

TEST_F(RegistrationBrokerIPCTest, maintenance_lease_drains_pending_work_and_resumes_admissions_after_end)
{
    auto ep = endpoint();
    RegistrationBrokerLimits limits;
    limits.flushDelay = std::chrono::hours{1};
    RegistrationBrokerServer server{ordinary->config, ep, limits};
    RegistrationBrokerClient client{ordinary->config, ep};
    auto before = pathInfo("before-maintenance");
    client.acceptPathRegistrationGroup({{before.path, before}});

    auto token = client.beginMaintenance(MaintenanceKind::VerifyStore);
    EXPECT_TRUE(ordinary->isValidPath(before.path));
    EXPECT_EQ(client.getStats().maintenanceCount, 1);
    client.endMaintenance(token);

    auto after = pathInfo("after-maintenance");
    EXPECT_NO_THROW(client.acceptPathRegistrationGroup({{after.path, after}}));
}

TEST_F(RegistrationBrokerIPCTest, maintenance_lease_pins_its_owner_connection_while_other_pool_traffic_runs)
{
    auto ep = endpoint();
    std::binary_semaphore statsEntered{0};
    std::binary_semaphore allowStats{0};
    RegistrationBrokerServer server{
        ordinary->config,
        ep,
        {},
        8,
        {},
        {},
        RegistrationBrokerServerTestHooks{
            .beforeDispatch = [&](RegistrationBrokerOp operation) {
                if (operation == RegistrationBrokerOp::GetStats) {
                    statsEntered.release();
                    allowStats.acquire();
                }
            },
        }};
    RegistrationBrokerClient client{ordinary->config, ep, 2};
    auto token = client.beginMaintenance(MaintenanceKind::GarbageCollect);

    auto stats = std::async(std::launch::async, [&] { return client.getStats(); });
    ASSERT_TRUE(statsEntered.try_acquire_for(std::chrono::seconds{5}));
    auto ending = std::async(std::launch::async, [&] { client.endMaintenance(token); });
    auto endStatus = ending.wait_for(std::chrono::seconds{5});

    allowStats.release();
    EXPECT_EQ(endStatus, std::future_status::ready);
    EXPECT_NO_THROW(ending.get());
    EXPECT_EQ(stats.get().epoch, ep.epoch);
}

TEST_F(RegistrationBrokerIPCTest, disconnecting_maintenance_owner_fails_epoch_and_closes_every_connection)
{
    auto ep = endpoint();
    std::binary_semaphore fatal{0};
    RegistrationBrokerServer server{
        ordinary->config, ep, {}, 8, {}, {}, RegistrationBrokerServerTestHooks{.afterFatal = [&] { fatal.release(); }}};
    RegistrationBrokerClient observer{ordinary->config, ep};
    auto owner = std::make_unique<RegistrationBrokerClient>(ordinary->config, ep);
    owner->beginMaintenance(MaintenanceKind::Generic);
    EXPECT_EQ(observer.getStats().epoch, ep.epoch);

    owner.reset();
    ASSERT_TRUE(fatal.try_acquire_for(std::chrono::seconds{5}));

    EXPECT_THROW(observer.getStats(), Error);
    RegistrationBrokerClient replacement{ordinary->config, ep};
    EXPECT_THROW(replacement.getStats(), Error);
}

TEST_F(RegistrationBrokerIPCTest, permanent_writer_failure_closes_listener_and_live_handlers)
{
    auto ep = endpoint();
    RegistrationBrokerLimits limits;
    limits.flushDelay = std::chrono::hours{1};
    std::binary_semaphore fatal{0};
    RegistrationBrokerServer server{
        ordinary->config,
        ep,
        limits,
        8,
        {},
        RegistrationBrokerFlusherTestHooks{
            .injectCommitFailure = [](uint64_t) { return RegistrationBrokerInjectedCommitFailure::Permanent; },
        },
        RegistrationBrokerServerTestHooks{.afterFatal = [&] { fatal.release(); }}};
    RegistrationBrokerClient client{ordinary->config, ep};
    auto info = pathInfo("fatal-writer");
    auto sequence = client.acceptPathRegistrationGroup({{info.path, info}});

    EXPECT_THROW(client.barrier(sequence), Error);
    ASSERT_TRUE(fatal.try_acquire_for(std::chrono::seconds{5}));

    EXPECT_THROW(client.getStats(), Error);
    RegistrationBrokerClient replacement{ordinary->config, ep};
    EXPECT_THROW(replacement.getStats(), Error);
}

TEST_F(RegistrationBrokerIPCTest, peer_uid_mismatch_is_rejected_and_socket_descriptors_are_close_on_exec)
{
    auto ep = endpoint();
    std::atomic<int> listenerFlags{-1};
    std::atomic<int> acceptedFlags{-1};
    std::binary_semaphore accepted{0};
    auto wrongUid = static_cast<uint64_t>(::geteuid() == 0 ? 1 : 0);
    RegistrationBrokerServer server{
        ordinary->config,
        ep,
        {},
        8,
        {},
        {},
        RegistrationBrokerServerTestHooks{
            .expectedPeerUid = wrongUid,
            .afterListenerCreated = [&](Descriptor fd) { listenerFlags.store(::fcntl(fd, F_GETFD)); },
            .afterConnectionAccepted =
                [&](Descriptor fd) {
                    acceptedFlags.store(::fcntl(fd, F_GETFD));
                    accepted.release();
                },
        }};
    auto clientSocket = connect(ep.socketPath);
    EXPECT_NE(::fcntl(clientSocket.get(), F_GETFD) & FD_CLOEXEC, 0);
    ASSERT_TRUE(accepted.try_acquire_for(std::chrono::seconds{5}));
    clientSocket.close();
    RegistrationBrokerClient client{ordinary->config, ep};

    EXPECT_THROW(client.getStats(), Error);
    ASSERT_TRUE(accepted.try_acquire_for(std::chrono::seconds{5}));
    EXPECT_NE(listenerFlags.load() & FD_CLOEXEC, 0);
    EXPECT_NE(acceptedFlags.load() & FD_CLOEXEC, 0);
}

TEST_F(RegistrationBrokerIPCTest, one_connection_never_has_more_than_one_request_in_flight)
{
    auto ep = endpoint();
    std::binary_semaphore entered{0};
    std::binary_semaphore continueDispatch{0};
    RegistrationBrokerServer server{
        ordinary->config,
        ep,
        {},
        8,
        {},
        {},
        RegistrationBrokerServerTestHooks{
            .beforeDispatch =
                [&](RegistrationBrokerOp operation) {
                    if (operation == RegistrationBrokerOp::GetStats) {
                        entered.release();
                        continueDispatch.acquire();
                    }
                },
        }};
    RegistrationBrokerClient client{ordinary->config, ep, 1};

    auto first = std::async(std::launch::async, [&] { return client.getStats(); });
    ASSERT_TRUE(entered.try_acquire_for(std::chrono::seconds{5}));
    auto second = std::async(std::launch::async, [&] { return client.getStats(); });
    EXPECT_FALSE(entered.try_acquire_for(std::chrono::milliseconds{100}));

    continueDispatch.release();
    EXPECT_EQ(first.get().epoch, ep.epoch);
    ASSERT_TRUE(entered.try_acquire_for(std::chrono::seconds{5}));
    continueDispatch.release();
    EXPECT_EQ(second.get().epoch, ep.epoch);
}

TEST_F(RegistrationBrokerIPCTest, malformed_request_is_isolated_to_its_connection)
{
    auto ep = endpoint();
    RegistrationBrokerServer server{ordinary->config, ep};
    auto socket = connect(ep.socketPath);
    FdSink sink{socket.get()};
    FdSource source{socket.get()};
    auto handshake = RegistrationBrokerHandshake{
        .version = registrationBrokerProtocolVersion,
        .storeDir = ordinary->storeDir,
        .stateDir = ordinary->config->stateDir.get().string(),
        .cookie = ep.cookie,
        .epoch = ep.epoch,
    };
    writeRegistrationBrokerFrame(sink, makeRegistrationBrokerRequest(*ordinary->config, 1, handshake));
    sink.flush();
    EXPECT_TRUE(
        std::holds_alternative<RegistrationBrokerHandshakeResponse>(
            readRegistrationBrokerResponse(*ordinary->config, readRegistrationBrokerFrame(source))));

    StringSink malformedPayload;
    malformedPayload << std::numeric_limits<uint64_t>::max();
    writeRegistrationBrokerFrame(
        sink,
        {.requestId = 2,
         .operation = RegistrationBrokerOp::QueryPendingHashPart,
         .payload = std::move(malformedPayload.s)});
    sink.flush();
    EXPECT_TRUE(
        std::holds_alternative<RegistrationBrokerErrorResponse>(
            readRegistrationBrokerResponse(*ordinary->config, readRegistrationBrokerFrame(source))));

    RegistrationBrokerClient other{ordinary->config, ep};
    EXPECT_EQ(other.getStats().epoch, ep.epoch);
}

TEST_F(RegistrationBrokerIPCTest, quiesce_closes_listener_and_wakes_live_handlers)
{
    auto ep = endpoint();
    RegistrationBrokerServer server{ordinary->config, ep};
    RegistrationBrokerClient connected{ordinary->config, ep};
    EXPECT_EQ(connected.getStats().epoch, ep.epoch);

    server.quiesce();

    EXPECT_THROW(connected.getStats(), Error);
    RegistrationBrokerClient replacement{ordinary->config, ep};
    EXPECT_THROW(replacement.getStats(), Error);
}

TEST_F(RegistrationBrokerIPCTest, mutation_disconnect_after_send_is_indeterminate_and_not_retried)
{
    auto ep = endpoint();
    std::atomic<uint64_t> mutationFrames{0};
    RegistrationBrokerServer server{
        ordinary->config,
        ep,
        {},
        8,
        {},
        {},
        RegistrationBrokerServerTestHooks{
            .disconnectBeforeDispatch =
                [&](RegistrationBrokerOp operation) {
                    if (operation != RegistrationBrokerOp::AcceptPathRegistrationGroup)
                        return false;
                    return ++mutationFrames == 1;
                },
        }};
    RegistrationBrokerClient client{ordinary->config, ep, 1};
    auto info = pathInfo("indeterminate");

    EXPECT_THROW(client.acceptPathRegistrationGroup({{info.path, info}}), Error);
    EXPECT_EQ(mutationFrames.load(), 1);
    EXPECT_EQ(client.getStats().lastAcceptedSequence, 0);
}

TEST_F(RegistrationBrokerIPCTest, failed_pre_request_connection_is_recreated_on_the_next_call)
{
    auto ep = endpoint();
    RegistrationBrokerClient client{ordinary->config, ep, 1};
    EXPECT_THROW(client.getStats(), Error);

    RegistrationBrokerServer server{ordinary->config, ep};
    EXPECT_EQ(client.getStats().epoch, ep.epoch);
}

TEST_F(RegistrationBrokerIPCTest, completed_handlers_are_continuously_reaped_under_connection_churn)
{
    auto ep = endpoint();
    std::mutex countsMutex;
    std::condition_variable countsChanged;
    size_t retainedHandlers = 0;
    size_t maximumRetainedHandlers = 0;
    RegistrationBrokerServer server{
        ordinary->config,
        ep,
        {},
        8,
        {},
        {},
        RegistrationBrokerServerTestHooks{
            .afterHandlerCountChanged = [&](size_t count) {
                {
                    std::lock_guard lock{countsMutex};
                    retainedHandlers = count;
                    maximumRetainedHandlers = std::max(maximumRetainedHandlers, count);
                }
                countsChanged.notify_all();
            },
        }};

    for (size_t iteration = 0; iteration < 200; ++iteration) {
        if (iteration % 3 == 0) {
            auto handshake = RegistrationBrokerHandshake{
                .version = registrationBrokerProtocolVersion,
                .storeDir = ordinary->storeDir,
                .stateDir = ordinary->config->stateDir.get().string(),
                .cookie = ep.cookie + "-rejected",
                .epoch = ep.epoch,
            };
            EXPECT_NE(rejectedHandshake(ep, std::move(handshake)).status, 0);
        } else {
            RegistrationBrokerClient client{ordinary->config, ep, 1};
            EXPECT_EQ(client.getStats().epoch, ep.epoch);
        }

        std::unique_lock lock{countsMutex};
        ASSERT_TRUE(countsChanged.wait_for(
            lock, std::chrono::seconds{5}, [&] { return retainedHandlers == 0; }));
    }

    EXPECT_LE(maximumRetainedHandlers, 1);
}

TEST_F(RegistrationBrokerIPCTest, duplicate_request_id_closes_only_that_connection)
{
    auto ep = endpoint();
    RegistrationBrokerServer server{ordinary->config, ep};
    auto socket = connect(ep.socketPath);
    FdSink sink{socket.get()};
    FdSource source{socket.get()};
    auto handshake = RegistrationBrokerHandshake{
        .version = registrationBrokerProtocolVersion,
        .storeDir = ordinary->storeDir,
        .stateDir = ordinary->config->stateDir.get().string(),
        .cookie = ep.cookie,
        .epoch = ep.epoch,
    };
    writeRegistrationBrokerFrame(sink, makeRegistrationBrokerRequest(*ordinary->config, 1, handshake));
    sink.flush();
    (void) readRegistrationBrokerFrame(source);
    auto request = makeRegistrationBrokerRequest(*ordinary->config, 2, RegistrationBrokerGetStats{});
    writeRegistrationBrokerFrame(sink, request);
    sink.flush();
    (void) readRegistrationBrokerFrame(source);

    writeRegistrationBrokerFrame(sink, request);
    sink.flush();
    EXPECT_THROW(readRegistrationBrokerFrame(source), Error);

    RegistrationBrokerClient other{ordinary->config, ep};
    EXPECT_EQ(other.getStats().epoch, ep.epoch);
}

TEST_F(RegistrationBrokerIPCTest, authenticated_quiesce_request_acknowledges_before_stopping_server)
{
    auto ep = endpoint();
    RegistrationBrokerServer server{ordinary->config, ep};
    auto socket = connect(ep.socketPath);
    FdSink sink{socket.get()};
    FdSource source{socket.get()};
    auto handshake = RegistrationBrokerHandshake{
        .version = registrationBrokerProtocolVersion,
        .storeDir = ordinary->storeDir,
        .stateDir = ordinary->config->stateDir.get().string(),
        .cookie = ep.cookie,
        .epoch = ep.epoch,
    };
    writeRegistrationBrokerFrame(sink, makeRegistrationBrokerRequest(*ordinary->config, 1, handshake));
    sink.flush();
    (void) readRegistrationBrokerFrame(source);
    writeRegistrationBrokerFrame(
        sink, makeRegistrationBrokerRequest(*ordinary->config, 2, RegistrationBrokerQuiesce{}));
    sink.flush();

    EXPECT_TRUE(
        std::holds_alternative<RegistrationBrokerEmpty>(
            readRegistrationBrokerResponse(*ordinary->config, readRegistrationBrokerFrame(source))));
    RegistrationBrokerClient replacement{ordinary->config, ep};
    EXPECT_THROW(replacement.getStats(), Error);
}

TEST_F(RegistrationBrokerIPCTest, authenticated_quiesce_ack_waits_until_pending_work_is_durable)
{
    auto ep = endpoint();
    RegistrationBrokerLimits limits;
    limits.flushDelay = std::chrono::hours{1};
    std::binary_semaphore selected{0};
    std::binary_semaphore allowCommit{0};
    RegistrationBrokerServer server{
        ordinary->config,
        ep,
        limits,
        8,
        {},
        RegistrationBrokerFlusherTestHooks{
            .afterSelectionBeforeBegin = [&](const FlushBatch &) {
                selected.release();
                allowCommit.acquire();
            },
        }};
    RegistrationBrokerClient producer{ordinary->config, ep};
    auto info = pathInfo("quiesce-ack-durable");
    producer.acceptPathRegistrationGroup({{info.path, info}});

    auto socket = connect(ep.socketPath);
    FdSink sink{socket.get()};
    FdSource source{socket.get()};
    writeRegistrationBrokerFrame(
        sink,
        makeRegistrationBrokerRequest(
            *ordinary->config,
            1,
            RegistrationBrokerHandshake{
                .version = registrationBrokerProtocolVersion,
                .storeDir = ordinary->storeDir,
                .stateDir = ordinary->config->stateDir.get().string(),
                .cookie = ep.cookie,
                .epoch = ep.epoch,
            }));
    sink.flush();
    (void) readRegistrationBrokerFrame(source);

    writeRegistrationBrokerFrame(
        sink, makeRegistrationBrokerRequest(*ordinary->config, 2, RegistrationBrokerQuiesce{}));
    sink.flush();
    auto response = std::async(std::launch::async, [&] {
        return readRegistrationBrokerResponse(*ordinary->config, readRegistrationBrokerFrame(source));
    });

    ASSERT_TRUE(selected.try_acquire_for(std::chrono::seconds{5}));
    EXPECT_EQ(response.wait_for(std::chrono::milliseconds{100}), std::future_status::timeout);
    allowCommit.release();
    EXPECT_TRUE(std::holds_alternative<RegistrationBrokerEmpty>(response.get()));
    EXPECT_TRUE(ordinary->isValidPath(info.path));
}

TEST_F(RegistrationBrokerIPCTest, normal_destruction_drains_pending_work_before_stopping_flusher)
{
    auto ep = endpoint();
    RegistrationBrokerLimits limits;
    limits.flushDelay = std::chrono::hours{1};
    std::binary_semaphore beforeSelection{0};
    std::binary_semaphore allowSelection{0};
    std::binary_semaphore stopRequested{0};
    auto server = std::make_unique<RegistrationBrokerServer>(
        ordinary->config,
        ep,
        limits,
        8,
        RegistrationBrokerFlusherConfig{},
        RegistrationBrokerFlusherTestHooks{
            .afterAdmissionBeforeSelection = [&] {
                beforeSelection.release();
                allowSelection.acquire();
            },
            .afterStopRequested = [&] { stopRequested.release(); },
        });
    RegistrationBrokerClient client{ordinary->config, ep};
    auto info = pathInfo("destructor-durable");
    client.acceptPathRegistrationGroup({{info.path, info}});

    auto destroying = std::async(std::launch::async, [&] { server.reset(); });
    ASSERT_TRUE(beforeSelection.try_acquire_for(std::chrono::seconds{5}));
    EXPECT_FALSE(stopRequested.try_acquire_for(std::chrono::milliseconds{100}));
    allowSelection.release();
    EXPECT_NO_THROW(destroying.get());
    EXPECT_TRUE(stopRequested.try_acquire_for(std::chrono::seconds{5}));
    EXPECT_TRUE(ordinary->isValidPath(info.path));
}

} // namespace
} // namespace nix
