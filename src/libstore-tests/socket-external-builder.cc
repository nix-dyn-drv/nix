#include <gtest/gtest.h>

#include "nix/store/build/socket-external-builder.hh"
#include "nix/util/file-system.hh"
#include "nix/util/unix-domain-socket.hh"

#include <fcntl.h>
#include <signal.h>
#include <sys/socket.h>
#include <thread>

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

} // namespace nix
