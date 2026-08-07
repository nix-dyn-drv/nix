#include "nix/store/build/socket-external-builder.hh"
#include "nix/util/logging.hh"
#include "nix/util/unix-domain-socket.hh"

#include <array>
#include <cassert>
#include <chrono>
#include <map>
#include <mutex>
#include <sys/socket.h>
#include <unistd.h>

namespace nix {

namespace {

using Clock = std::chrono::steady_clock;

uint64_t elapsedNs(Clock::time_point start)
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count();
}

struct EndpointKey
{
    std::filesystem::path socketPath;
    std::string protocol;
    auto operator<=>(const EndpointKey &) const = default;
};

struct EndpointState
{
    AutoCloseFD control;
    uint64_t capacity = 0;
    uint64_t active = 0;
    bool connectedBefore = false;
};

AutoCloseFD createSeqPacketSocket()
{
    AutoCloseFD fd{socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0)};
    if (fd.get() == -1)
        throw SysError("creating external builder seqpacket socket");
    return fd;
}

std::pair<AutoCloseFD, AutoCloseFD> createLifecycleSocketPair()
{
    std::array<Descriptor, 2> lifecycleFds;
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, lifecycleFds.data()) == -1)
        throw SysError("creating external builder lifecycle socket pair");
    return {AutoCloseFD{lifecycleFds[0]}, AutoCloseFD{lifecycleFds[1]}};
}

PersistentBuilderHello receiveHello(Descriptor control, std::string_view expectedProtocol)
{
    auto helloMessage = recvPersistentBuilderMessage(control);
    if (!helloMessage.descriptors.empty())
        throw PersistentBuilderProtocolError("external builder Hello carried descriptors");
    auto * hello = std::get_if<PersistentBuilderHello>(&helloMessage.message);
    if (!hello)
        throw PersistentBuilderProtocolError("external builder did not send Hello");
    if (hello->protocol != expectedProtocol)
        throw PersistentBuilderProtocolError(
            "external builder protocol is '%s', expected '%s'", hello->protocol, expectedProtocol);
    if (hello->maxParallelRequests == 0)
        throw PersistentBuilderProtocolError("external builder reports zero parallel requests");
    return std::move(*hello);
}

std::pair<AutoCloseFD, PersistentBuilderHello>
connectSocketExternalBuilder(const std::filesystem::path & socketPath, std::string_view expectedProtocol)
{
    auto control = createSeqPacketSocket();
    nix::connect(control.get(), socketPath);
    auto hello = receiveHello(control.get(), expectedProtocol);
    return {std::move(control), std::move(hello)};
}

void validateAcceptedReply(const ReceivedPersistentBuilderMessage & reply, uint64_t requestId)
{
    if (auto * error = std::get_if<PersistentBuilderError>(&reply.message)) {
        if (error->requestId != requestId)
            throw PersistentBuilderProtocolError("external builder Error request ID mismatch");
        throw Error("external builder rejected request: %s", error->message);
    }
    auto * accepted = std::get_if<PersistentBuildAccepted>(&reply.message);
    if (!accepted)
        throw PersistentBuilderProtocolError("external builder did not accept request");
    if (accepted->requestId != requestId)
        throw PersistentBuilderProtocolError("external builder Accepted request ID mismatch");
    if (!reply.descriptors.empty())
        throw PersistentBuilderProtocolError("external builder Accepted carried descriptors");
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

SocketExternalBuild
submitSocketExternalBuildRequest(Descriptor control, const PersistentBuildRequest & request, Descriptor pty)
{
    auto [clientLifecycle, serviceLifecycle] = createLifecycleSocketPair();
    std::array<Descriptor, 2> descriptors{pty, serviceLifecycle.get()};
    sendPersistentBuilderMessage(control, request, descriptors);

    auto reply = recvPersistentBuilderMessage(control);
    validateAcceptedReply(reply, request.requestId);

    return SocketExternalBuild{
        .requestId = request.requestId,
        .lifecycle = std::move(clientLifecycle),
        .lease = {},
    };
}

} // namespace

struct SocketExternalBuilderPoolState
{
    std::mutex mutex;
    std::map<EndpointKey, std::shared_ptr<EndpointState>> endpoints;
    uint64_t nextRequestId = 1;
    SocketExternalBuilderStatsSnapshot stats;
};

struct SocketExternalBuilderLease
{
    std::shared_ptr<SocketExternalBuilderPoolState> pool;
    std::shared_ptr<EndpointState> endpoint;

    SocketExternalBuilderLease(
        std::shared_ptr<SocketExternalBuilderPoolState> pool, std::shared_ptr<EndpointState> endpoint)
        : pool(std::move(pool))
        , endpoint(std::move(endpoint))
    {
    }

    ~SocketExternalBuilderLease()
    {
        std::lock_guard lock(pool->mutex);
        assert(endpoint->active > 0);
        --endpoint->active;
    }
};

SocketExternalBuilderPool::SocketExternalBuilderPool()
    : state(std::make_shared<SocketExternalBuilderPoolState>())
{
}

SocketExternalBuilderPool::~SocketExternalBuilderPool() = default;

SocketExternalBuilderPool & processSocketExternalBuilderPool()
{
    static SocketExternalBuilderPool pool;
    return pool;
}

SocketExternalBuilderStatsSnapshot SocketExternalBuilderPool::snapshot() const
{
    std::lock_guard lock(state->mutex);
    return state->stats;
}

SocketExternalBuilderStatsSnapshot SocketExternalBuilderPool::takeStats()
{
    std::lock_guard lock(state->mutex);
    auto stats = state->stats;
    state->stats = {};
    return stats;
}

void SocketExternalBuilderPool::logSummaryAndReset()
{
    auto stats = takeStats();
    constexpr uint64_t nsPerMs = 1000000;
    printInfo(
        "socket external builder: pid=%d delta=1 connections=%d handshakes=%d requests=%d reconnects=%d "
        "protocol-failures=%d "
        "connect-hello-ms=%d submit-accepted-ms=%d restricted-daemon-ms=%d submitted-check-ms=%d "
        "realisation-registration-ms=%d",
        getpid(),
        stats.connections,
        stats.handshakes,
        stats.requests,
        stats.reconnects,
        stats.protocolFailures,
        stats.connectHelloNs / nsPerMs,
        stats.submitAcceptedNs / nsPerMs,
        stats.restrictedDaemonSetupNs / nsPerMs,
        stats.submittedOutputCheckNs / nsPerMs,
        stats.realisationRegistrationNs / nsPerMs);
}

void SocketExternalBuilderPool::recordRestrictedDaemonSetup(std::chrono::nanoseconds elapsed)
{
    std::lock_guard lock(state->mutex);
    state->stats.restrictedDaemonSetupNs += elapsed.count();
}

void SocketExternalBuilderPool::recordSubmittedOutputCheck(std::chrono::nanoseconds elapsed)
{
    std::lock_guard lock(state->mutex);
    state->stats.submittedOutputCheckNs += elapsed.count();
}

void SocketExternalBuilderPool::recordRealisationRegistration(std::chrono::nanoseconds elapsed)
{
    std::lock_guard lock(state->mutex);
    state->stats.realisationRegistrationNs += elapsed.count();
}

SocketExternalBuild SocketExternalBuilderPool::submit(
    const std::filesystem::path & socketPath, std::string_view protocol, PersistentBuildRequest request, Descriptor pty)
{
    if (request.requestId != 0)
        throw PersistentBuilderProtocolError("pooled external builder request ID must be zero");
    if (protocol == "external-build-v1") {
        if (!request.outputName.empty())
            throw PersistentBuilderProtocolError("external-build-v1 does not support submitted outputs");
    } else if (protocol == "external-build-v2") {
        if (!request.outputName.empty() && request.outputName != "out")
            throw PersistentBuilderProtocolError("external-build-v2 output name must be empty or 'out'");
    } else
        throw PersistentBuilderProtocolError("unsupported external builder protocol '%s'", protocol);

    if (protocol == "external-build-v1") {
        {
            std::lock_guard lock(state->mutex);
            request.requestId = state->nextRequestId++;
        }
        auto connectStart = Clock::now();
        auto connected = [&] {
            try {
                return connectSocketExternalBuilder(socketPath, protocol);
            } catch (...) {
                std::lock_guard lock(state->mutex);
                ++state->stats.protocolFailures;
                throw;
            }
        }();
        {
            std::lock_guard lock(state->mutex);
            ++state->stats.connections;
            ++state->stats.handshakes;
            state->stats.connectHelloNs += elapsedNs(connectStart);
        }

        auto submitStart = Clock::now();
        try {
            auto build = submitSocketExternalBuildRequest(connected.first.get(), request, pty);
            std::lock_guard lock(state->mutex);
            ++state->stats.requests;
            state->stats.submitAcceptedNs += elapsedNs(submitStart);
            return build;
        } catch (...) {
            std::lock_guard lock(state->mutex);
            ++state->stats.protocolFailures;
            throw;
        }
    }

    std::lock_guard lock(state->mutex);
    request.requestId = state->nextRequestId++;
    EndpointKey key{.socketPath = socketPath, .protocol = std::string{protocol}};
    auto & endpoint = state->endpoints[key];
    if (!endpoint)
        endpoint = std::make_shared<EndpointState>();

    if (!endpoint->control) {
        auto start = Clock::now();
        try {
            auto [control, hello] = connectSocketExternalBuilder(socketPath, protocol);
            if (hello.executionModel != "threaded-submit")
                throw PersistentBuilderProtocolError(
                    "external-build-v2 execution model is '%s', expected 'threaded-submit'", hello.executionModel);
            endpoint->control = std::move(control);
            endpoint->capacity = hello.maxParallelRequests;
            ++state->stats.connections;
            ++state->stats.handshakes;
            if (endpoint->connectedBefore)
                ++state->stats.reconnects;
            endpoint->connectedBefore = true;
            state->stats.connectHelloNs += elapsedNs(start);
        } catch (...) {
            ++state->stats.protocolFailures;
            throw;
        }
    }

    if (endpoint->active >= endpoint->capacity)
        throw PersistentBuilderProtocolError(
            "external builder is at advertised capacity (%d requests)", endpoint->capacity);

    auto start = Clock::now();
    SocketExternalBuild build;
    try {
        build = submitSocketExternalBuildRequest(endpoint->control.get(), request, pty);
    } catch (...) {
        try {
            endpoint->control.close();
        } catch (...) {
        }
        endpoint->capacity = 0;
        ++state->stats.protocolFailures;
        throw;
    }

    ++endpoint->active;
    ++state->stats.requests;
    state->stats.submitAcceptedNs += elapsedNs(start);
    build.lease = std::make_shared<SocketExternalBuilderLease>(state, endpoint);
    return build;
}

SocketExternalBuild submitSocketExternalBuild(
    const std::filesystem::path & socketPath, const PersistentBuildRequest & request, Descriptor pty)
{
    if (request.requestId == 0)
        throw PersistentBuilderProtocolError("external builder request ID must be nonzero");

    auto [control, hello] = connectSocketExternalBuilder(socketPath, "external-build-v1");
    return submitSocketExternalBuildRequest(control.get(), request, pty);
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
