#pragma once
///@file

#include "nix/store/build/persistent-builder-protocol.hh"

#include <filesystem>

namespace nix {

/** State for one external build owned by a pre-existing socket service. */
struct SocketExternalBuild
{
    uint64_t requestId;
    AutoCloseFD lifecycle;
};

SocketExternalBuild submitSocketExternalBuild(
    const std::filesystem::path & socketPath,
    const PersistentBuildRequest & request,
    Descriptor pty);

PersistentBuildCompleted finishSocketExternalBuild(SocketExternalBuild build);

PersistentBuildCompleted cancelSocketExternalBuild(SocketExternalBuild build);

} // namespace nix
