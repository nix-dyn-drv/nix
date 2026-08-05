#include "nix/store/registration-broker.hh"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <vector>

#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#if defined(__APPLE__) || defined(__FreeBSD__)
#  include <sys/ucred.h>
#endif

#include "nix/store/pathlocks.hh"
#include "nix/util/file-system.hh"
#include "nix/util/serialise.hh"
#include "nix/util/unix-domain-socket.hh"

namespace nix {

namespace {

class BrokerSocketSink : public BufferedSink
{
    Descriptor fd;

    void writeUnbuffered(std::string_view data) override
    {
        while (!data.empty()) {
            ssize_t written;
            do {
                written = ::send(
                    fd,
                    data.data(),
                    data.size(),
#ifdef MSG_NOSIGNAL
                    MSG_NOSIGNAL
#else
                    0
#endif
                );
            } while (written == -1 && errno == EINTR);
            if (written == -1)
                throw SysError("writing registration broker socket");
            data.remove_prefix(static_cast<size_t>(written));
        }
    }

public:
    explicit BrokerSocketSink(Descriptor fd)
        : fd{fd}
    {
#ifdef SO_NOSIGPIPE
        int enabled = 1;
        if (::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &enabled, sizeof(enabled)) == -1)
            throw SysError("disabling SIGPIPE for registration broker socket");
#endif
    }

    ~BrokerSocketSink()
    {
        try {
            flush();
        } catch (...) {
        }
    }
};

uid_t peerUid(Descriptor remote)
{
#if defined(SO_PEERCRED)
#  if defined(__OpenBSD__)
    struct sockpeercred credentials;
#  else
    struct ucred credentials;
#  endif
    socklen_t length = sizeof(credentials);
    if (::getsockopt(remote, SOL_SOCKET, SO_PEERCRED, &credentials, &length) == -1)
        throw SysError("reading registration broker peer credentials");
    return credentials.uid;
#elif defined(LOCAL_PEERCRED)
#  if !defined(SOL_LOCAL)
#    define SOL_LOCAL 0
#  endif
    struct xucred credentials;
    socklen_t length = sizeof(credentials);
    if (::getsockopt(remote, SOL_LOCAL, LOCAL_PEERCRED, &credentials, &length) == -1)
        throw SysError("reading registration broker peer credentials");
    return credentials.cr_uid;
#else
    throw Error("registration broker peer credential authentication is unsupported on this platform");
#endif
}

} // namespace

struct RegistrationBrokerServer::Impl
{
    struct Handler
    {
        std::mutex socketMutex;
        Descriptor socket = INVALID_DESCRIPTOR;
        bool finished = false;
        std::jthread thread;
    };

    ref<const LocalStoreConfig> config;
    RegistrationBrokerEndpoint endpoint;
    RegistrationBrokerServerTestHooks serverTestHooks;
    uid_t expectedUid;
    RegistrationBrokerState state;
    RegistrationBrokerDatabase database;
    AutoCloseFD gcLock;
    RegistrationBrokerFlusher flusher;
    AutoCloseFD listener;
    std::atomic<Descriptor> listenerDescriptor{INVALID_DESCRIPTOR};
    std::atomic<bool> stopping{false};
    std::atomic<bool> fatalNotified{false};
    std::mutex listenerMutex;
    std::mutex handlersMutex;
    std::condition_variable handlersChanged;
    std::vector<std::unique_ptr<Handler>> handlers;
    std::jthread fatalThread;
    std::jthread reaperThread;
    std::jthread acceptThread;

    Impl(
        ref<const LocalStoreConfig> config,
        RegistrationBrokerEndpoint endpoint,
        RegistrationBrokerLimits limits,
        size_t readerConnections,
        RegistrationBrokerFlusherConfig flusherConfig,
        RegistrationBrokerFlusherTestHooks flusherTestHooks,
        RegistrationBrokerServerTestHooks serverTestHooks)
        : config{std::move(config)}
        , endpoint{std::move(endpoint)}
        , serverTestHooks{std::move(serverTestHooks)}
        , expectedUid{static_cast<uid_t>(this->serverTestHooks.expectedPeerUid.value_or(::geteuid()))}
        , state{this->endpoint.epoch, this->config->storeDir, limits}
        , database{this->config, readerConnections}
        , gcLock{openLockFile(this->config->stateDir.get() / "gc.lock", true)}
        , flusher{state, database, flusherConfig, std::move(flusherTestHooks)}
    {
        if (this->endpoint.cookie.empty())
            throw Error("registration broker authentication cookie must not be empty");
        if (!lockFile(gcLock.get(), ltRead, true))
            throw Error("could not acquire registration broker GC protection");

        auto socketPath = std::filesystem::path{this->endpoint.socketPath};
        createDirs(socketPath.parent_path());
        if (::chmod(socketPath.parent_path().c_str(), 0700) == -1)
            throw SysError("setting registration broker socket directory permissions");
        listener = createUnixDomainSocket(socketPath, 0600);
        listenerDescriptor.store(listener.get());
        if (this->serverTestHooks.afterListenerCreated)
            this->serverTestHooks.afterListenerCreated(listener.get());
        fatalThread = std::jthread{[this](std::stop_token stopToken) {
            if (state.waitForFatal(stopToken))
                closeForFatal();
        }};
        reaperThread = std::jthread{[this](std::stop_token stopToken) { reapHandlers(stopToken); }};
        acceptThread = std::jthread{[this](std::stop_token) { acceptConnections(); }};
    }

    ~Impl()
    {
        try {
            state.quiesceAndDrain();
        } catch (...) {
        }
        fatalThread.request_stop();
        if (fatalThread.joinable())
            fatalThread.join();
        closeTransports();
        if (acceptThread.joinable())
            acceptThread.join();

        {
            std::unique_lock lock{handlersMutex};
            handlersChanged.wait(lock, [&] { return handlers.empty(); });
        }
        reaperThread.request_stop();
        handlersChanged.notify_all();
        if (reaperThread.joinable())
            reaperThread.join();
        try {
            tryUnlink(endpoint.socketPath);
        } catch (...) {
        }
    }

    void stopAccepting() noexcept
    {
        stopping.store(true);
        std::lock_guard lock{listenerMutex};
        if (auto socket = listenerDescriptor.exchange(INVALID_DESCRIPTOR); socket != INVALID_DESCRIPTOR) {
            ::shutdown(socket, SHUT_RDWR);
            try {
                listener.close();
            } catch (...) {
            }
        }
    }

    void closeTransports() noexcept
    {
        stopAccepting();
        std::lock_guard lock{handlersMutex};
        for (auto & handler : handlers) {
            std::lock_guard socketLock{handler->socketMutex};
            if (auto socket = handler->socket; socket != INVALID_DESCRIPTOR)
                ::shutdown(socket, SHUT_RDWR);
        }
    }

    void failEpoch(std::string message) noexcept
    {
        try {
            state.fail(std::make_exception_ptr(Error(std::move(message))));
        } catch (...) {
        }
        closeForFatal();
    }

    void closeForFatal() noexcept
    {
        closeTransports();
        if (!fatalNotified.exchange(true) && serverTestHooks.afterFatal) {
            try {
                serverTestHooks.afterFatal();
            } catch (...) {
            }
        }
    }

    void acceptConnections() noexcept
    {
        while (!stopping.load()) {
            int remote;
            do {
#ifdef SOCK_CLOEXEC
                remote = ::accept4(listenerDescriptor.load(), nullptr, nullptr, SOCK_CLOEXEC);
#else
                remote = ::accept(listenerDescriptor.load(), nullptr, nullptr);
#endif
            } while (remote == -1 && errno == EINTR);
            if (remote == -1) {
                if (stopping.load() || errno == EBADF || errno == EINVAL)
                    return;
                try {
                    throw SysError("accepting registration broker connection");
                } catch (...) {
                    state.fail(std::current_exception());
                }
                stopAccepting();
                return;
            }

            AutoCloseFD socket{remote};
            Handler * registeredHandler = nullptr;
            try {
#ifndef SOCK_CLOEXEC
                unix::closeOnExec(remote);
#endif
                if (serverTestHooks.afterConnectionAccepted)
                    serverTestHooks.afterConnectionAccepted(remote);
                auto handler = std::make_unique<Handler>();
                auto * handlerPtr = handler.get();
                handlerPtr->socket = remote;
                {
                    std::lock_guard lock{handlersMutex};
                    handlers.push_back(std::move(handler));
                }
                notifyHandlerCountChanged();
                registeredHandler = handlerPtr;
                handlerPtr->thread = std::jthread{[this, handlerPtr, socket = std::move(socket)]() mutable {
                    serveConnection(socket.get());
                    {
                        std::lock_guard lock{handlerPtr->socketMutex};
                        try {
                            socket.close();
                        } catch (...) {
                        }
                        handlerPtr->socket = INVALID_DESCRIPTOR;
                    }
                    {
                        std::lock_guard lock{handlersMutex};
                        handlerPtr->finished = true;
                    }
                    handlersChanged.notify_all();
                }};
            } catch (...) {
                if (registeredHandler) {
                    {
                        std::lock_guard lock{registeredHandler->socketMutex};
                        registeredHandler->socket = INVALID_DESCRIPTOR;
                    }
                    {
                        std::lock_guard lock{handlersMutex};
                        registeredHandler->finished = true;
                    }
                    handlersChanged.notify_all();
                }
            }
        }
    }

    void notifyHandlerCountChanged() noexcept
    {
        if (!serverTestHooks.afterHandlerCountChanged)
            return;
        size_t count;
        {
            std::lock_guard lock{handlersMutex};
            count = handlers.size();
        }
        try {
            serverTestHooks.afterHandlerCountChanged(count);
        } catch (...) {
        }
    }

    void reapHandlers(std::stop_token stopToken) noexcept
    {
        while (true) {
            std::vector<std::unique_ptr<Handler>> joining;
            {
                std::unique_lock lock{handlersMutex};
                handlersChanged.wait(lock, [&] {
                    return stopToken.stop_requested()
                           || std::any_of(handlers.begin(), handlers.end(), [](const auto & handler) {
                                  return handler->finished;
                              });
                });
                for (auto i = handlers.begin(); i != handlers.end();) {
                    if ((*i)->finished) {
                        joining.push_back(std::move(*i));
                        i = handlers.erase(i);
                    } else
                        ++i;
                }
                if (stopToken.stop_requested() && handlers.empty())
                    return;
            }
            notifyHandlerCountChanged();
            joining.clear();
            handlersChanged.notify_all();
        }
    }

    void serveConnection(Descriptor remote) noexcept
    {
        std::optional<MaintenanceToken> maintenanceToken;
        try {
            if (peerUid(remote) != expectedUid)
                throw Error("registration broker peer UID does not match server UID");

            FdSource source{remote};
            BrokerSocketSink sink{remote};
            RegistrationBrokerRequestIdValidator requestIds;

            auto handshakeFrame = readRegistrationBrokerFrame(source);
            requestIds.accept(handshakeFrame.requestId);
            try {
                if (handshakeFrame.operation != RegistrationBrokerOp::Handshake)
                    throw Error("first registration broker request must be a handshake");
                auto handshake =
                    std::get<RegistrationBrokerHandshake>(readRegistrationBrokerRequest(*config, handshakeFrame));
                if (handshake.version != registrationBrokerProtocolVersion)
                    throw Error("registration broker protocol version mismatch");
                if (handshake.storeDir != config->storeDir)
                    throw Error("registration broker store directory mismatch");
                if (handshake.stateDir != config->stateDir.get().string())
                    throw Error("registration broker state directory mismatch");
                if (handshake.cookie != endpoint.cookie)
                    throw Error("registration broker authentication cookie mismatch");
                if (handshake.epoch != endpoint.epoch)
                    throw Error("registration broker epoch mismatch");
            } catch (Error & error) {
                writeRegistrationBrokerFrame(
                    sink,
                    makeRegistrationBrokerResponse(
                        *config,
                        handshakeFrame.requestId,
                        handshakeFrame.operation,
                        RegistrationBrokerErrorResponse{
                            .status = error.info().status,
                            .message = error.message(),
                        }));
                sink.flush();
                return;
            }

            writeRegistrationBrokerFrame(
                sink,
                makeRegistrationBrokerResponse(
                    *config,
                    handshakeFrame.requestId,
                    RegistrationBrokerOp::Handshake,
                    RegistrationBrokerHandshakeResponse{endpoint.epoch}));
            sink.flush();

            while (!stopping.load()) {
                auto frame = readRegistrationBrokerFrame(source);
                requestIds.accept(frame.requestId);
                RegistrationBrokerResponse response;
                try {
                    auto request = readRegistrationBrokerRequest(*config, frame);
                    if (serverTestHooks.disconnectBeforeDispatch
                        && serverTestHooks.disconnectBeforeDispatch(frame.operation)) {
                        ::shutdown(remote, SHUT_RDWR);
                        return;
                    }
                    if (serverTestHooks.beforeDispatch)
                        serverTestHooks.beforeDispatch(frame.operation);
                    response = dispatch(frame, std::move(request), maintenanceToken);
                } catch (Error & error) {
                    response = RegistrationBrokerErrorResponse{
                        .status = error.info().status,
                        .message = error.message(),
                    };
                } catch (std::exception & error) {
                    response = RegistrationBrokerErrorResponse{.status = 1, .message = error.what()};
                }
                writeRegistrationBrokerFrame(
                    sink, makeRegistrationBrokerResponse(*config, frame.requestId, frame.operation, response));
                sink.flush();
                if (frame.operation == RegistrationBrokerOp::Quiesce
                    && std::holds_alternative<RegistrationBrokerEmpty>(response)) {
                    closeTransports();
                    return;
                }
            }
        } catch (...) {
            if (maintenanceToken)
                failEpoch("registration broker maintenance owner disconnected");
        }
    }

    RegistrationBrokerResponse dispatch(
        RegistrationBrokerFrame & frame,
        RegistrationBrokerRequest request,
        std::optional<MaintenanceToken> & maintenanceToken)
    {
        auto encodedFrameBytes = frame.payload.size() + 3 * sizeof(uint64_t);
        return std::visit(
            [&](auto && value) -> RegistrationBrokerResponse {
                using T = std::decay_t<decltype(value)>;
                if constexpr (std::is_same_v<T, RegistrationBrokerAcceptPathRegistrationGroup>) {
                    ValidPathInfos infos;
                    for (auto & path : value.group.paths)
                        if (!infos.emplace(path.info.path, std::move(path.info)).second)
                            throw Error("duplicate path in registration broker group");
                    return RegistrationBrokerAccepted{
                        state.acceptPathRegistrationGroup(std::move(infos), database, encodedFrameBytes)};
                } else if constexpr (std::is_same_v<T, RegistrationBrokerAcceptRealisationBatch>) {
                    return RegistrationBrokerAccepted{
                        state.acceptRealisationBatch(std::move(value.batch.realisations), database, encodedFrameBytes)};
                } else if constexpr (std::is_same_v<T, RegistrationBrokerAddSignatures>) {
                    return RegistrationBrokerAccepted{state.addSignatures(
                        std::move(value.command.path),
                        std::move(value.command.signatures),
                        database,
                        encodedFrameBytes)};
                } else if constexpr (std::is_same_v<T, RegistrationBrokerQueryPendingPathInfo>) {
                    return RegistrationBrokerPathInfo{state.queryPendingPathInfo(value.path)};
                } else if constexpr (std::is_same_v<T, RegistrationBrokerQueryPendingValidity>) {
                    return RegistrationBrokerValidity{state.queryPendingValidity(value.path)};
                } else if constexpr (std::is_same_v<T, RegistrationBrokerSnapshotPendingPaths>) {
                    return state.snapshotPendingPaths();
                } else if constexpr (std::is_same_v<T, RegistrationBrokerSnapshotPendingReferrers>) {
                    return state.snapshotPendingReferrers(value.path);
                } else if constexpr (std::is_same_v<T, RegistrationBrokerQueryPendingValidDerivers>) {
                    return state.queryPendingValidDerivers(value.path);
                } else if constexpr (std::is_same_v<T, RegistrationBrokerQueryPendingDerivationOutputs>) {
                    return state.queryPendingDerivationOutputs(value.path);
                } else if constexpr (std::is_same_v<T, RegistrationBrokerQueryPendingHashPart>) {
                    return RegistrationBrokerStorePath{state.queryPendingHashPart(value.hashPart)};
                } else if constexpr (std::is_same_v<T, RegistrationBrokerQueryPendingRealisation>) {
                    return RegistrationBrokerRealisation{state.queryPendingRealisation(value.id)};
                } else if constexpr (std::is_same_v<T, RegistrationBrokerBarrier>) {
                    state.barrier(value.target);
                    return RegistrationBrokerAccepted{value.target};
                } else if constexpr (std::is_same_v<T, RegistrationBrokerBeginMaintenance>) {
                    if (maintenanceToken)
                        throw Error("connection already owns a registration broker maintenance lease");
                    auto token = state.beginMaintenance();
                    lockFile(gcLock.get(), ltNone, false);
                    maintenanceToken = token;
                    return RegistrationBrokerMaintenanceLease{token};
                } else if constexpr (std::is_same_v<T, RegistrationBrokerEndMaintenance>) {
                    if (!maintenanceToken || *maintenanceToken != value.token)
                        throw Error("connection does not own the registration broker maintenance token");
                    if (!lockFile(gcLock.get(), ltRead, true))
                        throw Error("could not reacquire registration broker GC protection");
                    state.endMaintenance(value.token);
                    maintenanceToken.reset();
                    return RegistrationBrokerEmpty{};
                } else if constexpr (std::is_same_v<T, RegistrationBrokerGetStats>) {
                    return state.getStats();
                } else if constexpr (std::is_same_v<T, RegistrationBrokerQuiesce>) {
                    state.quiesceAndDrain();
                    return RegistrationBrokerEmpty{};
                } else {
                    throw Error("registration broker operation is not implemented");
                }
            },
            std::move(request));
    }
};

RegistrationBrokerServer::RegistrationBrokerServer(
    ref<const LocalStoreConfig> config,
    RegistrationBrokerEndpoint endpoint,
    RegistrationBrokerLimits limits,
    size_t readerConnections,
    RegistrationBrokerFlusherConfig flusherConfig,
    RegistrationBrokerFlusherTestHooks flusherTestHooks,
    RegistrationBrokerServerTestHooks serverTestHooks)
    : impl{std::make_unique<Impl>(
          std::move(config),
          std::move(endpoint),
          limits,
          readerConnections,
          flusherConfig,
          std::move(flusherTestHooks),
          std::move(serverTestHooks))}
{
}

RegistrationBrokerServer::~RegistrationBrokerServer() = default;

void RegistrationBrokerServer::quiesce()
{
    impl->state.quiesceAndDrain();
    impl->closeTransports();
}

} // namespace nix
