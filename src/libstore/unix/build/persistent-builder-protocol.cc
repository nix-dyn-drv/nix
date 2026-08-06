#include "nix/store/build/persistent-builder-protocol.hh"

#include "nix/util/serialise.hh"
#include "nix/util/signals.hh"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <limits>
#include <set>
#include <sys/socket.h>

namespace nix {

void PersistentBuilderProtocolError::anchor() {}

namespace {

constexpr std::string_view magic = "nix-pb";
constexpr uint64_t wireVersion = 1;

void writeBoundedString(StringSink & sink, std::string_view value)
{
    if (value.size() > persistentBuilderMaxStringSize)
        throw PersistentBuilderProtocolError("persistent builder string exceeds %d bytes", persistentBuilderMaxStringSize);
    sink << value;
}

std::string readBoundedString(StringSource & source)
{
    return readString(source, persistentBuilderMaxStringSize);
}

void writeStrings(StringSink & sink, const std::vector<std::string> & values)
{
    if (values.size() > persistentBuilderMaxCollectionSize)
        throw PersistentBuilderProtocolError("persistent builder collection contains too many entries");
    sink << values.size();
    for (auto & value : values)
        writeBoundedString(sink, value);
}

std::vector<std::string> readStrings(StringSource & source)
{
    auto count = readNum<size_t>(source);
    if (count > persistentBuilderMaxCollectionSize)
        throw PersistentBuilderProtocolError("persistent builder collection contains too many entries");
    std::vector<std::string> result;
    result.reserve(count);
    while (count--)
        result.push_back(readBoundedString(source));
    return result;
}

void writePairs(
    StringSink & sink,
    const std::vector<std::pair<std::string, std::string>> & values,
    std::string_view kind)
{
    if (values.size() > persistentBuilderMaxCollectionSize)
        throw PersistentBuilderProtocolError("persistent builder %s collection contains too many entries", kind);
    std::set<std::string_view> keys;
    sink << values.size();
    for (auto & [key, value] : values) {
        if (!keys.insert(key).second)
            throw PersistentBuilderProtocolError("duplicate persistent builder %s key '%s'", kind, key);
        writeBoundedString(sink, key);
        writeBoundedString(sink, value);
    }
}

std::vector<std::pair<std::string, std::string>> readPairs(StringSource & source, std::string_view kind)
{
    auto count = readNum<size_t>(source);
    if (count > persistentBuilderMaxCollectionSize)
        throw PersistentBuilderProtocolError("persistent builder %s collection contains too many entries", kind);
    std::vector<std::pair<std::string, std::string>> result;
    std::set<std::string> keys;
    result.reserve(count);
    while (count--) {
        auto key = readBoundedString(source);
        auto value = readBoundedString(source);
        if (!keys.insert(key).second)
            throw PersistentBuilderProtocolError("duplicate persistent builder %s key '%s'", kind, key);
        result.emplace_back(std::move(key), std::move(value));
    }
    return result;
}

uint64_t tagOf(const PersistentBuilderMessage & message)
{
    return std::visit(
        overloaded{
            [](const PersistentBuilderHello &) { return uint64_t(PersistentBuilderMessageType::Hello); },
            [](const PersistentBuildRequest &) { return uint64_t(PersistentBuilderMessageType::Build); },
            [](const PersistentBuildStarted &) { return uint64_t(PersistentBuilderMessageType::Started); },
            [](const PersistentBuilderError &) { return uint64_t(PersistentBuilderMessageType::Error); },
            [](const PersistentBuilderShutdown &) { return uint64_t(PersistentBuilderMessageType::Shutdown); },
            [](const PersistentBuildAccepted &) { return uint64_t(PersistentBuilderMessageType::Accepted); },
            [](const PersistentBuildCompleted &) { return uint64_t(PersistentBuilderMessageType::Completed); },
            [](const PersistentBuildCancel &) { return uint64_t(PersistentBuilderMessageType::Cancel); },
        },
        message);
}

void validateDescriptors(const PersistentBuilderMessage & message, size_t count)
{
    if (std::holds_alternative<PersistentBuildRequest>(message)) {
        if (count == 1 || count == 2)
            return;
        throw PersistentBuilderProtocolError(
            "persistent builder Build message expected one or two descriptors but received %d", count);
    }
    if (count != 0)
        throw PersistentBuilderProtocolError(
            "persistent builder message expected no descriptors but received %d", count);
}

} // namespace

std::string encodePersistentBuilderMessage(const PersistentBuilderMessage & message)
{
    StringSink sink;
    writeBoundedString(sink, magic);
    sink << wireVersion << tagOf(message);

    std::visit(
        overloaded{
            [&](const PersistentBuilderHello & hello) {
                writeBoundedString(sink, hello.protocol);
                writeBoundedString(sink, hello.executionModel);
                sink << hello.maxParallelRequests;
            },
            [&](const PersistentBuildRequest & request) {
                sink << request.requestId;
                writeBoundedString(sink, request.derivationName);
                writeBoundedString(sink, request.outputName);
                writeStrings(sink, request.argv);
                writePairs(sink, request.environment, "environment");
                writeBoundedString(sink, request.cwd);
                writeStrings(sink, request.inputPaths);
                writePairs(sink, request.scratchOutputs, "output");
                writeBoundedString(sink, request.topTmpDir);
                writeBoundedString(sink, request.tmpDirInSandbox);
                writeBoundedString(sink, request.storeDir);
                writeBoundedString(sink, request.realStoreDir);
                writeBoundedString(sink, request.system);
            },
            [&](const PersistentBuildStarted & started) {
                if (started.pid <= 0)
                    throw PersistentBuilderProtocolError("persistent builder returned invalid PID %d", started.pid);
                sink << started.requestId << uint64_t(started.pid);
            },
            [&](const PersistentBuilderError & error) {
                sink << error.requestId;
                writeBoundedString(sink, error.message);
            },
            [&](const PersistentBuilderShutdown &) {},
            [&](const PersistentBuildAccepted & accepted) {
                sink << accepted.requestId;
            },
            [&](const PersistentBuildCompleted & completed) {
                if (completed.exitStatus < 0 || completed.exitStatus > std::numeric_limits<int32_t>::max())
                    throw PersistentBuilderProtocolError(
                        "persistent builder completion exit status is outside the POSIX wait status range");
                sink << completed.requestId << uint64_t(completed.exitStatus);
                writeBoundedString(sink, completed.diagnostic);
            },
            [&](const PersistentBuildCancel & cancel) {
                sink << cancel.requestId;
            },
        },
        message);

    if (sink.s.size() > persistentBuilderMaxPacketSize)
        throw PersistentBuilderProtocolError("persistent builder packet exceeds %d bytes", persistentBuilderMaxPacketSize);
    return std::move(sink.s);
}

ReceivedPersistentBuilderMessage
decodePersistentBuilderMessage(std::string_view packet, std::vector<AutoCloseFD> descriptors)
{
    if (packet.size() > persistentBuilderMaxPacketSize)
        throw PersistentBuilderProtocolError("persistent builder packet exceeds %d bytes", persistentBuilderMaxPacketSize);

    try {
        StringSource source{packet};
        if (readBoundedString(source) != magic)
            throw PersistentBuilderProtocolError("invalid persistent builder protocol magic");
        auto version = readNum<uint64_t>(source);
        if (version != wireVersion)
            throw PersistentBuilderProtocolError("unsupported persistent builder wire version %d", version);

        auto tag = readNum<uint64_t>(source);
        PersistentBuilderMessage message;
        switch (PersistentBuilderMessageType(tag)) {
        case PersistentBuilderMessageType::Hello: {
            auto protocol = readBoundedString(source);
            auto executionModel = readBoundedString(source);
            auto maximum = readNum<uint64_t>(source);
            message = PersistentBuilderHello{
                .protocol = std::move(protocol),
                .executionModel = std::move(executionModel),
                .maxParallelRequests = maximum,
            };
            break;
        }
        case PersistentBuilderMessageType::Build:
            message = PersistentBuildRequest{
                .requestId = readNum<uint64_t>(source),
                .derivationName = readBoundedString(source),
                .outputName = readBoundedString(source),
                .argv = readStrings(source),
                .environment = readPairs(source, "environment"),
                .cwd = readBoundedString(source),
                .inputPaths = readStrings(source),
                .scratchOutputs = readPairs(source, "output"),
                .topTmpDir = readBoundedString(source),
                .tmpDirInSandbox = readBoundedString(source),
                .storeDir = readBoundedString(source),
                .realStoreDir = readBoundedString(source),
                .system = readBoundedString(source),
            };
            break;
        case PersistentBuilderMessageType::Started: {
            auto requestId = readNum<uint64_t>(source);
            auto pid = readNum<uint64_t>(source);
            if (pid == 0 || pid > uint64_t(std::numeric_limits<int64_t>::max()))
                throw PersistentBuilderProtocolError("persistent builder returned invalid PID %d", pid);
            message = PersistentBuildStarted{.requestId = requestId, .pid = int64_t(pid)};
            break;
        }
        case PersistentBuilderMessageType::Error:
            message = PersistentBuilderError{
                .requestId = readNum<uint64_t>(source),
                .message = readBoundedString(source),
            };
            break;
        case PersistentBuilderMessageType::Shutdown:
            message = PersistentBuilderShutdown{};
            break;
        case PersistentBuilderMessageType::Accepted:
            message = PersistentBuildAccepted{.requestId = readNum<uint64_t>(source)};
            break;
        case PersistentBuilderMessageType::Completed: {
            auto requestId = readNum<uint64_t>(source);
            auto exitStatus = readNum<uint64_t>(source);
            if (exitStatus > uint64_t(std::numeric_limits<int32_t>::max()))
                throw PersistentBuilderProtocolError(
                    "persistent builder completion exit status is outside the POSIX wait status range");
            message = PersistentBuildCompleted{
                .requestId = requestId,
                .exitStatus = int64_t(exitStatus),
                .diagnostic = readBoundedString(source),
            };
            break;
        }
        case PersistentBuilderMessageType::Cancel:
            message = PersistentBuildCancel{.requestId = readNum<uint64_t>(source)};
            break;
        default:
            throw PersistentBuilderProtocolError("unknown persistent builder message tag %d", tag);
        }

        if (source.pos != source.s.size())
            throw PersistentBuilderProtocolError("persistent builder packet has trailing bytes");
        validateDescriptors(message, descriptors.size());
        return {.message = std::move(message), .descriptors = std::move(descriptors)};
    } catch (PersistentBuilderProtocolError &) {
        throw;
    } catch (Error & error) {
        throw PersistentBuilderProtocolError("malformed persistent builder packet: %s", error.what());
    }
}

void sendPersistentBuilderMessage(
    Descriptor socket,
    const PersistentBuilderMessage & message,
    std::span<const Descriptor> descriptors)
{
    validateDescriptors(message, descriptors.size());
    auto packet = encodePersistentBuilderMessage(message);
    struct iovec iov{
        .iov_base = packet.data(),
        .iov_len = packet.size(),
    };
    std::array<std::byte, CMSG_SPACE(sizeof(int) * 3)> control{};
    struct msghdr msg{
        .msg_iov = &iov,
        .msg_iovlen = 1,
    };
    if (!descriptors.empty()) {
        msg.msg_control = control.data();
        msg.msg_controllen = control.size();
        auto * cmsg = CMSG_FIRSTHDR(&msg);
        cmsg->cmsg_level = SOL_SOCKET;
        cmsg->cmsg_type = SCM_RIGHTS;
        cmsg->cmsg_len = CMSG_LEN(sizeof(int) * descriptors.size());
        std::memcpy(CMSG_DATA(cmsg), descriptors.data(), sizeof(int) * descriptors.size());
    }

    int flags = 0;
#ifdef MSG_NOSIGNAL
    flags |= MSG_NOSIGNAL;
#endif
    ssize_t sent;
    do {
        sent = sendmsg(socket, &msg, flags);
    } while (sent < 0 && errno == EINTR);
    if (sent < 0)
        throw SysError("sending persistent builder packet");
    if (size_t(sent) != packet.size())
        throw PersistentBuilderProtocolError("short persistent builder packet send");
}

ReceivedPersistentBuilderMessage recvPersistentBuilderMessage(Descriptor socket)
{
    std::string packet(persistentBuilderMaxPacketSize, '\0');
    struct iovec iov{
        .iov_base = packet.data(),
        .iov_len = packet.size(),
    };
    alignas(struct cmsghdr) std::array<std::byte, CMSG_SPACE(sizeof(int) * 3)> control{};
    struct msghdr msg{
        .msg_iov = &iov,
        .msg_iovlen = 1,
        .msg_control = control.data(),
        .msg_controllen = control.size(),
    };

    int flags = 0;
#ifdef MSG_CMSG_CLOEXEC
    flags |= MSG_CMSG_CLOEXEC;
#endif
    ssize_t received;
    do {
        received = recvmsg(socket, &msg, flags);
    } while (received < 0 && errno == EINTR);
    if (received < 0)
        throw SysError("receiving persistent builder packet");
    if (received == 0)
        throw EndOfFile("persistent builder control socket closed");
    if (msg.msg_flags & (MSG_TRUNC | MSG_CTRUNC))
        throw PersistentBuilderProtocolError("truncated persistent builder packet or descriptor data");

    std::vector<AutoCloseFD> descriptors;
    for (auto * cmsg = CMSG_FIRSTHDR(&msg); cmsg; cmsg = CMSG_NXTHDR(&msg, cmsg)) {
        if (cmsg->cmsg_level != SOL_SOCKET || cmsg->cmsg_type != SCM_RIGHTS)
            throw PersistentBuilderProtocolError("unexpected persistent builder ancillary data");
        if (cmsg->cmsg_len < CMSG_LEN(0))
            throw PersistentBuilderProtocolError("malformed persistent builder descriptor data");
        auto bytes = cmsg->cmsg_len - CMSG_LEN(0);
        if (bytes % sizeof(int))
            throw PersistentBuilderProtocolError("malformed persistent builder descriptor data");
        auto count = bytes / sizeof(int);
        auto * fds = reinterpret_cast<int *>(CMSG_DATA(cmsg));
        for (size_t i = 0; i < count; ++i) {
#ifndef MSG_CMSG_CLOEXEC
            closeOnExec(fds[i]);
#endif
            descriptors.emplace_back(fds[i]);
        }
    }

    packet.resize(received);
    return decodePersistentBuilderMessage(packet, std::move(descriptors));
}

} // namespace nix
