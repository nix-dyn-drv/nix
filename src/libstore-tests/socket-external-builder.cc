#include <gtest/gtest.h>

#include "nix/store/build/socket-external-builder.hh"
#include "nix/util/file-system.hh"
#include "nix/util/unix-domain-socket.hh"

#include <array>
#include <atomic>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <thread>
#include <vector>

namespace nix {

namespace {

struct SocketPath
{
    std::filesystem::path dir = createTempDir();
    std::filesystem::path path = dir / "builder.sock";

    ~SocketPath()
    {
        std::filesystem::remove(path);
        std::filesystem::remove_all(dir);
    }
};

AutoCloseFD listenSeqPacket(const std::filesystem::path & path)
{
    AutoCloseFD listener{socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0)};
    if (listener.get() == -1)
        throw SysError("creating test seqpacket listener");
    nix::bind(listener.get(), path);
    if (listen(listener.get(), 4) == -1)
        throw SysError("listening on test seqpacket socket");
    return listener;
}

PersistentBuildRequest request(uint64_t id)
{
    return {
        .requestId = id,
        .derivationName = "edge-1",
        .outputName = "out",
        .argv = {"/bin/false"},
        .environment = {{"out", "/tmp/out"}},
        .cwd = "/tmp",
        .scratchOutputs = {{"out", "/tmp/out"}},
    };
}

} // namespace

TEST(SocketExternalBuilder, submitsTwoDescriptorsAndReadsCompletion)
{
    SocketPath socketPath;
    auto listener = listenSeqPacket(socketPath.path);
    std::thread server{[&] {
        AutoCloseFD control{accept4(listener.get(), nullptr, nullptr, SOCK_CLOEXEC)};
        ASSERT_NE(control.get(), -1);
        sendPersistentBuilderMessage(
            control.get(),
            PersistentBuilderHello{
                .protocol = "external-build-v1",
                .executionModel = "threaded-scratch",
                .maxParallelRequests = 1024,
            });
        auto received = recvPersistentBuilderMessage(control.get());
        ASSERT_EQ(received.descriptors.size(), 2);
        auto * build = std::get_if<PersistentBuildRequest>(&received.message);
        ASSERT_NE(build, nullptr);
        ASSERT_EQ(build->requestId, 41);
        sendPersistentBuilderMessage(control.get(), PersistentBuildAccepted{.requestId = 41});
        sendPersistentBuilderMessage(
            received.descriptors[1].get(),
            PersistentBuildCompleted{.requestId = 41, .exitStatus = 7 << 8, .diagnostic = "selected failure"});
    }};

    AutoCloseFD pty{open("/dev/null", O_WRONLY | O_CLOEXEC)};
    auto build = submitSocketExternalBuild(socketPath.path, request(41), pty.get());
    auto completed = finishSocketExternalBuild(std::move(build));
    EXPECT_EQ(completed.exitStatus, 7 << 8);
    EXPECT_EQ(completed.diagnostic, "selected failure");
    server.join();
}

TEST(SocketExternalBuilder, sendsCancellationOnLifecycleDescriptor)
{
    SocketPath socketPath;
    auto listener = listenSeqPacket(socketPath.path);
    std::thread server{[&] {
        AutoCloseFD control{accept4(listener.get(), nullptr, nullptr, SOCK_CLOEXEC)};
        ASSERT_NE(control.get(), -1);
        sendPersistentBuilderMessage(
            control.get(),
            PersistentBuilderHello{
                .protocol = "external-build-v1",
                .executionModel = "threaded-scratch",
                .maxParallelRequests = 1024,
            });
        auto received = recvPersistentBuilderMessage(control.get());
        sendPersistentBuilderMessage(control.get(), PersistentBuildAccepted{.requestId = 42});
        auto cancelled = recvPersistentBuilderMessage(received.descriptors[1].get());
        EXPECT_EQ(cancelled.message, PersistentBuilderMessage{PersistentBuildCancel{.requestId = 42}});
        sendPersistentBuilderMessage(
            received.descriptors[1].get(),
            PersistentBuildCompleted{.requestId = 42, .exitStatus = SIGKILL, .diagnostic = "cancelled"});
    }};

    AutoCloseFD pty{open("/dev/null", O_WRONLY | O_CLOEXEC)};
    auto build = submitSocketExternalBuild(socketPath.path, request(42), pty.get());
    auto completed = cancelSocketExternalBuild(std::move(build));
    EXPECT_EQ(completed.requestId, 42);
    EXPECT_EQ(completed.exitStatus, SIGKILL);
    server.join();
}

TEST(SocketExternalBuilder, rejectsWrongHelloProtocol)
{
    SocketPath socketPath;
    auto listener = listenSeqPacket(socketPath.path);
    std::thread server{[&] {
        AutoCloseFD control{accept4(listener.get(), nullptr, nullptr, SOCK_CLOEXEC)};
        ASSERT_NE(control.get(), -1);
        sendPersistentBuilderMessage(
            control.get(),
            PersistentBuilderHello{
                .protocol = "submit-v1",
                .executionModel = "threaded-submit",
                .maxParallelRequests = 1024,
            });
    }};

    AutoCloseFD pty{open("/dev/null", O_WRONLY | O_CLOEXEC)};
    EXPECT_THROW(submitSocketExternalBuild(socketPath.path, request(43), pty.get()), PersistentBuilderProtocolError);
    server.join();
}

TEST(SocketExternalBuilderPool, reusesOneVersion2HandshakeForTwoRequests)
{
    SocketPath socketPath;
    auto listener = listenSeqPacket(socketPath.path);
    std::atomic<unsigned> accepts{0};
    std::thread server{[&] {
        AutoCloseFD control{accept4(listener.get(), nullptr, nullptr, SOCK_CLOEXEC)};
        ASSERT_NE(control.get(), -1);
        ++accepts;
        sendPersistentBuilderMessage(
            control.get(),
            PersistentBuilderHello{
                .protocol = "external-build-v2",
                .executionModel = "threaded-submit",
                .maxParallelRequests = 2,
            });

        std::array<AutoCloseFD, 2> lifecycles;
        std::array<uint64_t, 2> ids;
        for (size_t i = 0; i < 2; ++i) {
            auto received = recvPersistentBuilderMessage(control.get());
            ASSERT_EQ(received.descriptors.size(), 2);
            auto * build = std::get_if<PersistentBuildRequest>(&received.message);
            ASSERT_NE(build, nullptr);
            ids[i] = build->requestId;
            lifecycles[i] = std::move(received.descriptors[1]);
            sendPersistentBuilderMessage(control.get(), PersistentBuildAccepted{.requestId = ids[i]});
        }

        sendPersistentBuilderMessage(
            lifecycles[1].get(), PersistentBuildCompleted{.requestId = ids[1], .exitStatus = 0});
        sendPersistentBuilderMessage(
            lifecycles[0].get(), PersistentBuildCompleted{.requestId = ids[0], .exitStatus = 0});
    }};

    SocketExternalBuilderPool pool;
    AutoCloseFD pty{open("/dev/null", O_WRONLY | O_CLOEXEC)};
    auto first = request(0);
    first.outputName.clear();
    auto second = first;
    auto build1 = pool.submit(socketPath.path, "external-build-v2", std::move(first), pty.get());
    auto build2 = pool.submit(socketPath.path, "external-build-v2", std::move(second), pty.get());
    EXPECT_EQ(finishSocketExternalBuild(std::move(build2)).exitStatus, 0);
    EXPECT_EQ(finishSocketExternalBuild(std::move(build1)).exitStatus, 0);
    server.join();

    EXPECT_EQ(accepts, 1);
    auto stats = pool.snapshot();
    EXPECT_EQ(stats.connections, 1);
    EXPECT_EQ(stats.handshakes, 1);
    EXPECT_EQ(stats.requests, 2);
}

TEST(SocketExternalBuilderPool, takingStatsKeepsVersion2ConnectionAlive)
{
    SocketPath socketPath;
    auto listener = listenSeqPacket(socketPath.path);
    std::atomic<unsigned> accepts{0};
    std::thread server{[&] {
        AutoCloseFD control{accept4(listener.get(), nullptr, nullptr, SOCK_CLOEXEC)};
        ASSERT_NE(control.get(), -1);
        ++accepts;
        sendPersistentBuilderMessage(
            control.get(),
            PersistentBuilderHello{
                .protocol = "external-build-v2",
                .executionModel = "threaded-submit",
                .maxParallelRequests = 2,
            });

        for (size_t i = 0; i < 2; ++i) {
            auto received = recvPersistentBuilderMessage(control.get());
            auto * build = std::get_if<PersistentBuildRequest>(&received.message);
            ASSERT_NE(build, nullptr);
            auto lifecycle = std::move(received.descriptors[1]);
            sendPersistentBuilderMessage(control.get(), PersistentBuildAccepted{.requestId = build->requestId});
            sendPersistentBuilderMessage(
                lifecycle.get(), PersistentBuildCompleted{.requestId = build->requestId, .exitStatus = 0});
        }
    }};

    SocketExternalBuilderPool pool;
    AutoCloseFD pty{open("/dev/null", O_WRONLY | O_CLOEXEC)};
    auto first = request(0);
    first.outputName.clear();
    EXPECT_EQ(
        finishSocketExternalBuild(pool.submit(socketPath.path, "external-build-v2", std::move(first), pty.get()))
            .exitStatus,
        0);
    auto firstStats = pool.takeStats();
    EXPECT_EQ(firstStats.connections, 1);
    EXPECT_EQ(firstStats.handshakes, 1);
    EXPECT_EQ(firstStats.requests, 1);

    auto second = request(0);
    second.outputName.clear();
    EXPECT_EQ(
        finishSocketExternalBuild(pool.submit(socketPath.path, "external-build-v2", std::move(second), pty.get()))
            .exitStatus,
        0);
    auto secondStats = pool.takeStats();
    server.join();

    EXPECT_EQ(accepts, 1);
    EXPECT_EQ(secondStats.connections, 0);
    EXPECT_EQ(secondStats.handshakes, 0);
    EXPECT_EQ(secondStats.requests, 1);
}

TEST(SocketExternalBuilderPool, processPoolReusesAcrossIndependentAccesses)
{
    SocketPath socketPath;
    auto listener = listenSeqPacket(socketPath.path);
    std::atomic<unsigned> accepts{0};
    std::thread server{[&] {
        AutoCloseFD control{accept4(listener.get(), nullptr, nullptr, SOCK_CLOEXEC)};
        ASSERT_NE(control.get(), -1);
        ++accepts;
        sendPersistentBuilderMessage(
            control.get(),
            PersistentBuilderHello{
                .protocol = "external-build-v2",
                .executionModel = "threaded-submit",
                .maxParallelRequests = 2,
            });

        std::array<AutoCloseFD, 2> lifecycles;
        for (size_t i = 0; i < lifecycles.size(); ++i) {
            auto received = recvPersistentBuilderMessage(control.get());
            auto * build = std::get_if<PersistentBuildRequest>(&received.message);
            ASSERT_NE(build, nullptr);
            lifecycles[i] = std::move(received.descriptors[1]);
            sendPersistentBuilderMessage(control.get(), PersistentBuildAccepted{.requestId = build->requestId});
            sendPersistentBuilderMessage(
                lifecycles[i].get(), PersistentBuildCompleted{.requestId = build->requestId, .exitStatus = 0});
        }
    }};

    AutoCloseFD pty{open("/dev/null", O_WRONLY | O_CLOEXEC)};
    auto first = request(0);
    first.outputName.clear();
    auto build1 =
        processSocketExternalBuilderPool().submit(socketPath.path, "external-build-v2", std::move(first), pty.get());
    EXPECT_EQ(finishSocketExternalBuild(std::move(build1)).exitStatus, 0);

    auto second = request(0);
    second.outputName.clear();
    auto build2 =
        processSocketExternalBuilderPool().submit(socketPath.path, "external-build-v2", std::move(second), pty.get());
    EXPECT_EQ(finishSocketExternalBuild(std::move(build2)).exitStatus, 0);
    server.join();

    EXPECT_EQ(accepts, 1);
}

TEST(SocketExternalBuilderPool, recordsOneShotVersion1PhasesSeparately)
{
    SocketPath socketPath;
    auto listener = listenSeqPacket(socketPath.path);
    std::thread server{[&] {
        AutoCloseFD control{accept4(listener.get(), nullptr, nullptr, SOCK_CLOEXEC)};
        ASSERT_NE(control.get(), -1);
        sendPersistentBuilderMessage(
            control.get(),
            PersistentBuilderHello{
                .protocol = "external-build-v1",
                .executionModel = "threaded-scratch",
                .maxParallelRequests = 1,
            });
        auto received = recvPersistentBuilderMessage(control.get());
        auto * build = std::get_if<PersistentBuildRequest>(&received.message);
        ASSERT_NE(build, nullptr);
        EXPECT_TRUE(build->outputName.empty());
        sendPersistentBuilderMessage(control.get(), PersistentBuildAccepted{.requestId = build->requestId});
        sendPersistentBuilderMessage(
            received.descriptors[1].get(), PersistentBuildCompleted{.requestId = build->requestId, .exitStatus = 0});
    }};

    SocketExternalBuilderPool pool;
    AutoCloseFD pty{open("/dev/null", O_WRONLY | O_CLOEXEC)};
    auto ordinary = request(0);
    ordinary.outputName.clear();
    auto build = pool.submit(socketPath.path, "external-build-v1", std::move(ordinary), pty.get());
    EXPECT_EQ(finishSocketExternalBuild(std::move(build)).exitStatus, 0);
    server.join();

    auto stats = pool.snapshot();
    EXPECT_EQ(stats.connections, 1);
    EXPECT_EQ(stats.handshakes, 1);
    EXPECT_EQ(stats.requests, 1);
    EXPECT_GT(stats.connectHelloNs, 0);
    EXPECT_GT(stats.submitAcceptedNs, 0);
}

TEST(SocketExternalBuilderPool, recordsSubmittedGoalPhases)
{
    SocketExternalBuilderPool pool;
    pool.recordRestrictedDaemonSetup(std::chrono::nanoseconds{11});
    pool.recordSubmittedOutputCheck(std::chrono::nanoseconds{13});
    pool.recordRealisationRegistration(std::chrono::nanoseconds{17});
    auto stats = pool.snapshot();
    EXPECT_EQ(stats.restrictedDaemonSetupNs, 11);
    EXPECT_EQ(stats.submittedOutputCheckNs, 13);
    EXPECT_EQ(stats.realisationRegistrationNs, 17);
}

TEST(SocketExternalBuilderPool, rejectsASecondRequestAtAdvertisedCapacity)
{
    SocketPath socketPath;
    auto listener = listenSeqPacket(socketPath.path);
    std::atomic<bool> sawSecondRequest{false};
    std::thread server{[&] {
        AutoCloseFD control{accept4(listener.get(), nullptr, nullptr, SOCK_CLOEXEC)};
        ASSERT_NE(control.get(), -1);
        sendPersistentBuilderMessage(
            control.get(),
            PersistentBuilderHello{
                .protocol = "external-build-v2",
                .executionModel = "threaded-submit",
                .maxParallelRequests = 1,
            });

        auto received = recvPersistentBuilderMessage(control.get());
        auto * build = std::get_if<PersistentBuildRequest>(&received.message);
        ASSERT_NE(build, nullptr);
        auto requestId = build->requestId;
        auto lifecycle = std::move(received.descriptors[1]);
        sendPersistentBuilderMessage(control.get(), PersistentBuildAccepted{.requestId = requestId});

        pollfd ready{.fd = control.get(), .events = POLLIN};
        if (poll(&ready, 1, 250) == 1) {
            auto unexpected = recvPersistentBuilderMessage(control.get());
            auto * second = std::get_if<PersistentBuildRequest>(&unexpected.message);
            ASSERT_NE(second, nullptr);
            sawSecondRequest = true;
            sendPersistentBuilderMessage(
                control.get(), PersistentBuilderError{.requestId = second->requestId, .message = "over capacity"});
        }

        sendPersistentBuilderMessage(
            lifecycle.get(), PersistentBuildCompleted{.requestId = requestId, .exitStatus = 0});
    }};

    SocketExternalBuilderPool pool;
    AutoCloseFD pty{open("/dev/null", O_WRONLY | O_CLOEXEC)};
    auto first = request(0);
    first.outputName.clear();
    auto second = first;
    auto build = pool.submit(socketPath.path, "external-build-v2", std::move(first), pty.get());
    EXPECT_THROW(
        pool.submit(socketPath.path, "external-build-v2", std::move(second), pty.get()),
        PersistentBuilderProtocolError);
    EXPECT_EQ(finishSocketExternalBuild(std::move(build)).exitStatus, 0);
    server.join();

    EXPECT_FALSE(sawSecondRequest);
    EXPECT_EQ(pool.snapshot().requests, 1);
}

TEST(SocketExternalBuilderPool, reconnectsWithoutReplayingTheFailedRequest)
{
    SocketPath socketPath;
    auto listener = listenSeqPacket(socketPath.path);
    std::vector<uint64_t> observedRequestIds;
    std::thread server{[&] {
        {
            AutoCloseFD control{accept4(listener.get(), nullptr, nullptr, SOCK_CLOEXEC)};
            ASSERT_NE(control.get(), -1);
            sendPersistentBuilderMessage(
                control.get(),
                PersistentBuilderHello{
                    .protocol = "external-build-v2",
                    .executionModel = "threaded-submit",
                    .maxParallelRequests = 2,
                });
            auto received = recvPersistentBuilderMessage(control.get());
            auto * build = std::get_if<PersistentBuildRequest>(&received.message);
            ASSERT_NE(build, nullptr);
            observedRequestIds.push_back(build->requestId);
            sendPersistentBuilderMessage(control.get(), PersistentBuildAccepted{.requestId = build->requestId});
            sendPersistentBuilderMessage(
                received.descriptors[1].get(),
                PersistentBuildCompleted{.requestId = build->requestId, .exitStatus = 0});

            auto ambiguous = recvPersistentBuilderMessage(control.get());
            auto * ambiguousBuild = std::get_if<PersistentBuildRequest>(&ambiguous.message);
            ASSERT_NE(ambiguousBuild, nullptr);
            observedRequestIds.push_back(ambiguousBuild->requestId);
        }

        AutoCloseFD control{accept4(listener.get(), nullptr, nullptr, SOCK_CLOEXEC)};
        ASSERT_NE(control.get(), -1);
        sendPersistentBuilderMessage(
            control.get(),
            PersistentBuilderHello{
                .protocol = "external-build-v2",
                .executionModel = "threaded-submit",
                .maxParallelRequests = 2,
            });
        auto received = recvPersistentBuilderMessage(control.get());
        auto * build = std::get_if<PersistentBuildRequest>(&received.message);
        ASSERT_NE(build, nullptr);
        observedRequestIds.push_back(build->requestId);
        sendPersistentBuilderMessage(control.get(), PersistentBuildAccepted{.requestId = build->requestId});
        sendPersistentBuilderMessage(
            received.descriptors[1].get(), PersistentBuildCompleted{.requestId = build->requestId, .exitStatus = 0});
    }};

    SocketExternalBuilderPool pool;
    AutoCloseFD pty{open("/dev/null", O_WRONLY | O_CLOEXEC)};
    auto first = request(0);
    first.outputName.clear();
    auto build1 = pool.submit(socketPath.path, "external-build-v2", std::move(first), pty.get());
    EXPECT_EQ(finishSocketExternalBuild(std::move(build1)).exitStatus, 0);

    auto failed = request(0);
    failed.outputName.clear();
    EXPECT_ANY_THROW(pool.submit(socketPath.path, "external-build-v2", std::move(failed), pty.get()));

    auto third = request(0);
    third.outputName.clear();
    auto build3 = pool.submit(socketPath.path, "external-build-v2", std::move(third), pty.get());
    EXPECT_EQ(finishSocketExternalBuild(std::move(build3)).exitStatus, 0);
    server.join();

    ASSERT_EQ(observedRequestIds.size(), 3);
    EXPECT_EQ(observedRequestIds[0], 1);
    EXPECT_EQ(observedRequestIds[1], 2);
    EXPECT_EQ(observedRequestIds[2], 3);
    EXPECT_EQ(pool.snapshot().reconnects, 1);
}

TEST(SocketExternalBuilderPool, releasesCapacityOnEveryRequestExitPath)
{
    SocketPath socketPath;
    auto listener = listenSeqPacket(socketPath.path);
    std::thread server{[&] {
        AutoCloseFD control{accept4(listener.get(), nullptr, nullptr, SOCK_CLOEXEC)};
        ASSERT_NE(control.get(), -1);
        sendPersistentBuilderMessage(
            control.get(),
            PersistentBuilderHello{
                .protocol = "external-build-v2",
                .executionModel = "threaded-submit",
                .maxParallelRequests = 1,
            });

        std::vector<AutoCloseFD> abandonedLifecycles;
        for (size_t i = 0; i < 5; ++i) {
            auto received = recvPersistentBuilderMessage(control.get());
            auto * build = std::get_if<PersistentBuildRequest>(&received.message);
            ASSERT_NE(build, nullptr);
            auto requestId = build->requestId;
            auto lifecycle = std::move(received.descriptors[1]);
            sendPersistentBuilderMessage(control.get(), PersistentBuildAccepted{.requestId = requestId});

            switch (i) {
            case 0:
                sendPersistentBuilderMessage(
                    lifecycle.get(), PersistentBuildCompleted{.requestId = requestId, .exitStatus = 0});
                break;
            case 1: {
                auto cancelled = recvPersistentBuilderMessage(lifecycle.get());
                EXPECT_EQ(cancelled.message, PersistentBuilderMessage{PersistentBuildCancel{.requestId = requestId}});
                sendPersistentBuilderMessage(
                    lifecycle.get(), PersistentBuildCompleted{.requestId = requestId, .exitStatus = SIGKILL});
                break;
            }
            case 2:
                abandonedLifecycles.push_back(std::move(lifecycle));
                break;
            case 3:
                sendPersistentBuilderMessage(
                    lifecycle.get(), PersistentBuildCompleted{.requestId = requestId + 100, .exitStatus = 0});
                break;
            case 4:
                sendPersistentBuilderMessage(
                    lifecycle.get(), PersistentBuildCompleted{.requestId = requestId, .exitStatus = 0});
                break;
            }
        }
    }};

    SocketExternalBuilderPool pool;
    AutoCloseFD pty{open("/dev/null", O_WRONLY | O_CLOEXEC)};
    auto submit = [&] {
        auto ordinary = request(0);
        ordinary.outputName.clear();
        return pool.submit(socketPath.path, "external-build-v2", std::move(ordinary), pty.get());
    };

    EXPECT_EQ(finishSocketExternalBuild(submit()).exitStatus, 0);
    EXPECT_EQ(cancelSocketExternalBuild(submit()).exitStatus, SIGKILL);
    {
        auto abandoned = submit();
    }
    EXPECT_THROW(finishSocketExternalBuild(submit()), PersistentBuilderProtocolError);
    EXPECT_EQ(finishSocketExternalBuild(submit()).exitStatus, 0);
    server.join();

    EXPECT_EQ(pool.snapshot().requests, 5);
}

TEST(SocketExternalBuilderPool, validatesOutputModeBeforeConnecting)
{
    SocketExternalBuilderPool pool;
    AutoCloseFD pty{open("/dev/null", O_WRONLY | O_CLOEXEC)};
    auto ordinaryV1 = request(0);
    EXPECT_THROW(
        pool.submit("/does/not/exist.sock", "external-build-v1", std::move(ordinaryV1), pty.get()),
        PersistentBuilderProtocolError);
    auto invalidV2 = request(0);
    invalidV2.outputName = "other";
    EXPECT_THROW(
        pool.submit("/does/not/exist.sock", "external-build-v2", std::move(invalidV2), pty.get()),
        PersistentBuilderProtocolError);

    SocketPath socketPath;
    auto listener = listenSeqPacket(socketPath.path);
    std::thread server{[&] {
        AutoCloseFD control{accept4(listener.get(), nullptr, nullptr, SOCK_CLOEXEC)};
        ASSERT_NE(control.get(), -1);
        sendPersistentBuilderMessage(
            control.get(),
            PersistentBuilderHello{
                .protocol = "external-build-v2",
                .executionModel = "threaded-submit",
                .maxParallelRequests = 2,
            });
        for (size_t i = 0; i < 2; ++i) {
            auto received = recvPersistentBuilderMessage(control.get());
            auto * build = std::get_if<PersistentBuildRequest>(&received.message);
            ASSERT_NE(build, nullptr);
            sendPersistentBuilderMessage(control.get(), PersistentBuildAccepted{.requestId = build->requestId});
            sendPersistentBuilderMessage(
                received.descriptors[1].get(),
                PersistentBuildCompleted{.requestId = build->requestId, .exitStatus = 0});
        }
    }};

    auto ordinaryV2 = request(0);
    ordinaryV2.outputName.clear();
    auto submittedV2 = request(0);
    auto ordinaryBuild = pool.submit(socketPath.path, "external-build-v2", std::move(ordinaryV2), pty.get());
    auto submittedBuild = pool.submit(socketPath.path, "external-build-v2", std::move(submittedV2), pty.get());
    EXPECT_EQ(finishSocketExternalBuild(std::move(ordinaryBuild)).exitStatus, 0);
    EXPECT_EQ(finishSocketExternalBuild(std::move(submittedBuild)).exitStatus, 0);
    server.join();
}

} // namespace nix
