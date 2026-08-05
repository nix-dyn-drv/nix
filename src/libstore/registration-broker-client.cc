#include "nix/store/registration-broker-client.hh"

#include <atomic>
#include <cerrno>
#include <limits>
#include <map>
#include <mutex>

#include <sys/socket.h>

#include "nix/util/pool.hh"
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

template<typename T>
T takeResponse(RegistrationBrokerResponse response)
{
    if (auto error = std::get_if<RegistrationBrokerErrorResponse>(&response)) {
        if (error->status > std::numeric_limits<unsigned int>::max())
            throw Error("registration broker returned an invalid error status");
        throw Error(static_cast<unsigned int>(error->status), error->message);
    }
    if (auto value = std::get_if<T>(&response))
        return std::move(*value);
    throw Error("registration broker returned an unexpected response payload");
}

} // namespace

struct RegistrationBrokerClient::Impl
{
    struct Connection
    {
        AutoCloseFD socket;
        BrokerSocketSink sink;
        FdSource source;
        uint64_t nextRequestId = 2;

        Connection(const StoreDirConfig & store, std::string_view stateDir, const RegistrationBrokerEndpoint & endpoint)
            : socket{connect(endpoint.socketPath)}
            , sink{socket.get()}
            , source{socket.get()}
        {
            auto frame = makeRegistrationBrokerRequest(
                store,
                1,
                RegistrationBrokerHandshake{
                    .version = registrationBrokerProtocolVersion,
                    .storeDir = store.storeDir,
                    .stateDir = std::string{stateDir},
                    .cookie = endpoint.cookie,
                    .epoch = endpoint.epoch,
                });
            writeRegistrationBrokerFrame(sink, frame);
            sink.flush();
            auto responseFrame = readRegistrationBrokerFrame(source);
            if (responseFrame.requestId != 1 || responseFrame.operation != RegistrationBrokerOp::Handshake)
                throw Error("registration broker returned a mismatched handshake response");
            auto response =
                takeResponse<RegistrationBrokerHandshakeResponse>(readRegistrationBrokerResponse(store, responseFrame));
            if (response.epoch != endpoint.epoch)
                throw Error("registration broker handshake returned an unexpected epoch");
        }
    };

    ref<const LocalStoreConfig> config;
    RegistrationBrokerEndpoint endpoint;
    Pool<Connection> connections;
    using ConnectionHandle = Pool<Connection>::Handle;
    std::mutex maintenanceMutex;
    std::map<MaintenanceToken, std::unique_ptr<ConnectionHandle>> maintenanceConnections;

    Impl(ref<const LocalStoreConfig> config, RegistrationBrokerEndpoint endpoint, size_t maxConnections)
        : config{std::move(config)}
        , endpoint{std::move(endpoint)}
        , connections{maxConnections, [this] {
                          return make_ref<Connection>(
                              *this->config, this->config->stateDir.get().string(), this->endpoint);
                      }}
    {
        if (maxConnections == 0)
            throw Error("registration broker client connection count must be non-zero");
    }

    ~Impl()
    {
        std::lock_guard lock{maintenanceMutex};
        for (auto & [_, connection] : maintenanceConnections)
            connection->markBad();
        maintenanceConnections.clear();
    }

    RegistrationBrokerResponse callOn(ConnectionHandle & connection, const RegistrationBrokerRequest & request)
    {
        if (connection->nextRequestId == std::numeric_limits<uint64_t>::max()) {
            connection.markBad();
            throw Error("registration broker request ID space exhausted");
        }
        auto requestId = connection->nextRequestId++;
        auto frame = makeRegistrationBrokerRequest(*config, requestId, request);
        try {
            writeRegistrationBrokerFrame(connection->sink, frame);
            connection->sink.flush();
            auto responseFrame = readRegistrationBrokerFrame(connection->source);
            if (responseFrame.requestId != requestId || responseFrame.operation != frame.operation)
                throw Error("registration broker returned a mismatched response");
            return readRegistrationBrokerResponse(*config, responseFrame);
        } catch (...) {
            connection.markBad();
            throw;
        }
    }

    RegistrationBrokerResponse call(const RegistrationBrokerRequest & request)
    {
        auto connection = connections.get();
        return callOn(connection, request);
    }
};

RegistrationBrokerClient::RegistrationBrokerClient(
    ref<const LocalStoreConfig> config, RegistrationBrokerEndpoint endpoint, size_t maxConnections)
    : impl{std::make_unique<Impl>(std::move(config), std::move(endpoint), maxConnections)}
{
}

RegistrationBrokerClient::~RegistrationBrokerClient() = default;

BrokerSequence RegistrationBrokerClient::acceptPathRegistrationGroup(const ValidPathInfos & infos)
{
    PreparedPathRegistrationGroup group;
    group.paths.reserve(infos.size());
    for (const auto & [_, info] : infos)
        group.paths.push_back({.info = info, .disposition = PathRegistrationDisposition::Insert});
    return takeResponse<RegistrationBrokerAccepted>(
               impl->call(RegistrationBrokerAcceptPathRegistrationGroup{std::move(group)}))
        .sequence;
}

BrokerSequence RegistrationBrokerClient::acceptRealisationBatch(std::span<const Realisation> realisations)
{
    PreparedRealisationBatch batch{.realisations = {realisations.begin(), realisations.end()}};
    return takeResponse<RegistrationBrokerAccepted>(
               impl->call(RegistrationBrokerAcceptRealisationBatch{std::move(batch)}))
        .sequence;
}

BrokerSequence RegistrationBrokerClient::addSignatures(const StorePath & path, const std::set<Signature> & signatures)
{
    AddSignaturesCommand command{.path = path, .signatures = signatures};
    return takeResponse<RegistrationBrokerAccepted>(impl->call(RegistrationBrokerAddSignatures{std::move(command)}))
        .sequence;
}

std::optional<ValidPathInfo> RegistrationBrokerClient::queryPendingPathInfo(const StorePath & path)
{
    return takeResponse<RegistrationBrokerPathInfo>(impl->call(RegistrationBrokerQueryPendingPathInfo{path})).info;
}

StorePathSet RegistrationBrokerClient::queryPendingValidity(const StorePathSet & paths)
{
    StorePathSet valid;
    for (const auto & path : paths)
        if (takeResponse<RegistrationBrokerValidity>(impl->call(RegistrationBrokerQueryPendingValidity{path})).valid)
            valid.insert(path);
    return valid;
}

PendingPathSnapshot RegistrationBrokerClient::snapshotPendingPaths()
{
    return takeResponse<RegistrationBrokerPaths>(impl->call(RegistrationBrokerSnapshotPendingPaths{}));
}

StorePathSet RegistrationBrokerClient::snapshotPendingReferrers(const StorePath & path)
{
    return takeResponse<RegistrationBrokerPaths>(impl->call(RegistrationBrokerSnapshotPendingReferrers{path})).paths;
}

StorePathSet RegistrationBrokerClient::queryPendingValidDerivers(const StorePath & path)
{
    return takeResponse<RegistrationBrokerPaths>(impl->call(RegistrationBrokerQueryPendingValidDerivers{path})).paths;
}

std::optional<PreparedDerivationOutputs> RegistrationBrokerClient::queryPendingDerivationOutputs(const StorePath & path)
{
    auto response = takeResponse<RegistrationBrokerDerivationOutputs>(
        impl->call(RegistrationBrokerQueryPendingDerivationOutputs{path}));
    if (response.outputs.empty())
        return std::nullopt;
    return std::move(response.outputs);
}

std::optional<StorePath> RegistrationBrokerClient::queryPendingHashPart(std::string_view hashPart)
{
    return takeResponse<RegistrationBrokerStorePath>(
               impl->call(RegistrationBrokerQueryPendingHashPart{std::string{hashPart}}))
        .path;
}

std::optional<UnkeyedRealisation> RegistrationBrokerClient::queryPendingRealisation(const DrvOutput & id)
{
    auto realisation =
        takeResponse<RegistrationBrokerRealisation>(impl->call(RegistrationBrokerQueryPendingRealisation{id}))
            .realisation;
    if (!realisation)
        return std::nullopt;
    return UnkeyedRealisation{.outPath = realisation->outPath, .signatures = std::move(realisation->signatures)};
}

void RegistrationBrokerClient::barrier(BrokerSequence through)
{
    auto accepted = takeResponse<RegistrationBrokerAccepted>(impl->call(RegistrationBrokerBarrier{through}));
    if (accepted.sequence != through)
        throw Error("registration broker barrier returned the wrong sequence");
}

MaintenanceToken RegistrationBrokerClient::beginMaintenance(MaintenanceKind kind)
{
    auto connection = std::make_unique<Impl::ConnectionHandle>(impl->connections.get());
    auto token =
        takeResponse<RegistrationBrokerMaintenanceLease>(
            impl->callOn(*connection, RegistrationBrokerBeginMaintenance{kind}))
            .token;
    try {
        std::lock_guard lock{impl->maintenanceMutex};
        if (!impl->maintenanceConnections.emplace(token, std::move(connection)).second)
            throw Error("registration broker returned a duplicate maintenance token");
    } catch (...) {
        if (connection)
            connection->markBad();
        throw;
    }
    return token;
}

void RegistrationBrokerClient::endMaintenance(MaintenanceToken token)
{
    std::lock_guard lock{impl->maintenanceMutex};
    auto connection = impl->maintenanceConnections.find(token);
    if (connection == impl->maintenanceConnections.end())
        throw Error("registration broker client does not own the maintenance token");
    takeResponse<RegistrationBrokerEmpty>(
        impl->callOn(*connection->second, RegistrationBrokerEndMaintenance{token}));
    impl->maintenanceConnections.erase(connection);
}

RegistrationBrokerStats RegistrationBrokerClient::getStats()
{
    return takeResponse<RegistrationBrokerStats>(impl->call(RegistrationBrokerGetStats{}));
}

} // namespace nix
