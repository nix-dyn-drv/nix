#include "nix/store/build/socket-external-builder.hh"
#include "nix/util/unix-domain-socket.hh"

#include <array>
#include <sys/socket.h>

namespace nix {

namespace {

AutoCloseFD createSeqPacketSocket()
{
    AutoCloseFD fd{socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0)};
    if (fd.get() == -1)
        throw SysError("creating external builder seqpacket socket");
    return fd;
}

PersistentBuildCompleted receiveCompletion(Descriptor lifecycle, uint64_t requestId)
{
    auto received = recvPersistentBuilderMessage(lifecycle);
    if (!received.descriptors.empty())
        throw PersistentBuilderProtocolError("external builder completion carried descriptors");
    auto * completed = std::get_if<PersistentBuildCompleted>(&received.message);
    if (!completed)
        throw PersistentBuilderProtocolError("external builder lifecycle returned a non-Completed message");
    if (completed->requestId != requestId)
        throw PersistentBuilderProtocolError("external builder Completed request ID mismatch");
    return std::move(*completed);
}

} // namespace

SocketExternalBuild submitSocketExternalBuild(
    const std::filesystem::path & socketPath,
    const PersistentBuildRequest & request,
    Descriptor pty)
{
    if (request.requestId == 0)
        throw PersistentBuilderProtocolError("external builder request ID must be nonzero");

    auto control = createSeqPacketSocket();
    nix::connect(control.get(), socketPath);

    auto helloMessage = recvPersistentBuilderMessage(control.get());
    if (!helloMessage.descriptors.empty())
        throw PersistentBuilderProtocolError("external builder Hello carried descriptors");
    auto * hello = std::get_if<PersistentBuilderHello>(&helloMessage.message);
    if (!hello)
        throw PersistentBuilderProtocolError("external builder did not send Hello");
    if (hello->protocol != "external-build-v1")
        throw PersistentBuilderProtocolError(
            "external builder protocol is '%s', expected 'external-build-v1'", hello->protocol);
    if (hello->maxParallelRequests == 0)
        throw PersistentBuilderProtocolError("external builder reports zero parallel requests");

    std::array<Descriptor, 2> lifecycleFds;
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, lifecycleFds.data()) == -1)
        throw SysError("creating external builder lifecycle socket pair");
    AutoCloseFD clientLifecycle{lifecycleFds[0]};
    AutoCloseFD serviceLifecycle{lifecycleFds[1]};

    std::array<Descriptor, 2> descriptors{pty, serviceLifecycle.get()};
    sendPersistentBuilderMessage(control.get(), request, descriptors);

    auto reply = recvPersistentBuilderMessage(control.get());
    if (auto * error = std::get_if<PersistentBuilderError>(&reply.message)) {
        if (error->requestId != request.requestId)
            throw PersistentBuilderProtocolError("external builder Error request ID mismatch");
        throw Error("external builder rejected request: %s", error->message);
    }
    auto * accepted = std::get_if<PersistentBuildAccepted>(&reply.message);
    if (!accepted)
        throw PersistentBuilderProtocolError("external builder did not accept request");
    if (accepted->requestId != request.requestId)
        throw PersistentBuilderProtocolError("external builder Accepted request ID mismatch");
    if (!reply.descriptors.empty())
        throw PersistentBuilderProtocolError("external builder Accepted carried descriptors");

    return SocketExternalBuild{
        .requestId = request.requestId,
        .lifecycle = std::move(clientLifecycle),
    };
}

PersistentBuildCompleted finishSocketExternalBuild(SocketExternalBuild build)
{
    return receiveCompletion(build.lifecycle.get(), build.requestId);
}

PersistentBuildCompleted cancelSocketExternalBuild(SocketExternalBuild build)
{
    sendPersistentBuilderMessage(build.lifecycle.get(), PersistentBuildCancel{.requestId = build.requestId});
    return receiveCompletion(build.lifecycle.get(), build.requestId);
}

} // namespace nix
