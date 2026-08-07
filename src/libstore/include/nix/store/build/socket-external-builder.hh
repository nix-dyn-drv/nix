#pragma once
///@file

#include "nix/store/build/persistent-builder-protocol.hh"

#include <chrono>
#include <filesystem>
#include <memory>
#include <string_view>

namespace nix {

struct SocketExternalBuilderLease;
struct SocketExternalBuilderPoolState;

struct SocketExternalBuilderStatsSnapshot
{
    uint64_t connections = 0;
    uint64_t handshakes = 0;
    uint64_t requests = 0;
    uint64_t reconnects = 0;
    uint64_t protocolFailures = 0;
    uint64_t connectHelloNs = 0;
    uint64_t submitAcceptedNs = 0;
    uint64_t restrictedDaemonSetupNs = 0;
    uint64_t submittedOutputCheckNs = 0;
    uint64_t realisationRegistrationNs = 0;
};

/** State for one external build owned by a pre-existing socket service. */
struct SocketExternalBuild
{
    uint64_t requestId;
    AutoCloseFD lifecycle;
    std::shared_ptr<SocketExternalBuilderLease> lease;
};

class SocketExternalBuilderPool
{
    std::shared_ptr<SocketExternalBuilderPoolState> state;

public:
    SocketExternalBuilderPool();
    ~SocketExternalBuilderPool();

    SocketExternalBuild submit(
        const std::filesystem::path & socketPath,
        std::string_view protocol,
        PersistentBuildRequest request,
        Descriptor pty);

    SocketExternalBuilderStatsSnapshot snapshot() const;
    SocketExternalBuilderStatsSnapshot takeStats();
    void logSummaryAndReset();
    void recordRestrictedDaemonSetup(std::chrono::nanoseconds elapsed);
    void recordSubmittedOutputCheck(std::chrono::nanoseconds elapsed);
    void recordRealisationRegistration(std::chrono::nanoseconds elapsed);
};

/** One pool per daemon client process, shared by all Worker operations. */
SocketExternalBuilderPool & processSocketExternalBuilderPool();

SocketExternalBuild submitSocketExternalBuild(
    const std::filesystem::path & socketPath, const PersistentBuildRequest & request, Descriptor pty);

PersistentBuildCompleted finishSocketExternalBuild(SocketExternalBuild build);

PersistentBuildCompleted cancelSocketExternalBuild(SocketExternalBuild build);

} // namespace nix
