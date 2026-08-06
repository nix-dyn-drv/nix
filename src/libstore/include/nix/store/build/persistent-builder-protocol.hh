#pragma once
///@file

#include "nix/util/error.hh"
#include "nix/util/file-descriptor.hh"

#include <cstdint>
#include <span>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace nix {

inline constexpr size_t persistentBuilderMaxPacketSize = 8 * 1024 * 1024;
inline constexpr size_t persistentBuilderMaxStringSize = 1024 * 1024;
inline constexpr size_t persistentBuilderMaxCollectionSize = 64 * 1024;

MakeError(PersistentBuilderProtocolError, Error);

enum class PersistentBuilderMessageType : uint64_t {
    Hello = 1,
    Build = 2,
    Started = 3,
    Error = 4,
    Shutdown = 5,
    Accepted = 6,
    Completed = 7,
    Cancel = 8,
};

struct PersistentBuilderHello
{
    std::string protocol;
    std::string executionModel;
    uint64_t maxParallelRequests;
    bool operator==(const PersistentBuilderHello &) const = default;
};

struct PersistentBuildRequest
{
    uint64_t requestId;
    std::string derivationName;
    std::string outputName;
    std::vector<std::string> argv;
    std::vector<std::pair<std::string, std::string>> environment;
    std::string cwd;
    std::vector<std::string> inputPaths;
    std::vector<std::pair<std::string, std::string>> scratchOutputs;
    std::string topTmpDir;
    std::string tmpDirInSandbox;
    std::string storeDir;
    std::string realStoreDir;
    std::string system;
    bool operator==(const PersistentBuildRequest &) const = default;
};

struct PersistentBuildStarted
{
    uint64_t requestId;
    int64_t pid;
    bool operator==(const PersistentBuildStarted &) const = default;
};

struct PersistentBuilderError
{
    uint64_t requestId;
    std::string message;
    bool operator==(const PersistentBuilderError &) const = default;
};

struct PersistentBuilderShutdown
{
    bool operator==(const PersistentBuilderShutdown &) const = default;
};

struct PersistentBuildAccepted
{
    uint64_t requestId;
    bool operator==(const PersistentBuildAccepted &) const = default;
};

struct PersistentBuildCompleted
{
    uint64_t requestId;
    int64_t exitStatus;
    std::string diagnostic;
    bool operator==(const PersistentBuildCompleted &) const = default;
};

struct PersistentBuildCancel
{
    uint64_t requestId;
    bool operator==(const PersistentBuildCancel &) const = default;
};

using PersistentBuilderMessage = std::variant<
    PersistentBuilderHello,
    PersistentBuildRequest,
    PersistentBuildStarted,
    PersistentBuilderError,
    PersistentBuilderShutdown,
    PersistentBuildAccepted,
    PersistentBuildCompleted,
    PersistentBuildCancel>;

struct ReceivedPersistentBuilderMessage
{
    PersistentBuilderMessage message;
    std::vector<AutoCloseFD> descriptors;
};

std::string encodePersistentBuilderMessage(const PersistentBuilderMessage & message);

ReceivedPersistentBuilderMessage
decodePersistentBuilderMessage(std::string_view packet, std::vector<AutoCloseFD> descriptors);

void sendPersistentBuilderMessage(
    Descriptor socket,
    const PersistentBuilderMessage & message,
    std::span<const Descriptor> descriptors = {});

ReceivedPersistentBuilderMessage recvPersistentBuilderMessage(Descriptor socket);

} // namespace nix
