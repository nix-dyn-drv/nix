#include <gtest/gtest.h>

#include "nix/store/build/persistent-builder-protocol.hh"

#include <array>
#include <fcntl.h>
#include <sys/socket.h>

namespace nix {

TEST(PersistentBuilderProtocol, startedGoldenFrame)
{
    auto encoded = encodePersistentBuilderMessage(PersistentBuildStarted{.requestId = 7, .pid = 42});

    const std::array<unsigned char, 48> expected{
        0x06, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        'n',  'i',  'x',  '-',  'p',  'b',  0x00, 0x00,
        0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x07, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x2a, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    };

    ASSERT_EQ(encoded.size(), expected.size());
    EXPECT_TRUE(std::ranges::equal(encoded, expected));
}

TEST(PersistentBuilderProtocol, submitHelloGoldenFrame)
{
    auto encoded = encodePersistentBuilderMessage(PersistentBuilderHello{
        .protocol = "submit-v1",
        .executionModel = "threaded-submit",
        .maxParallelRequests = 24,
    });

    const std::array<unsigned char, 88> expected{
        0x06, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        'n',  'i',  'x',  '-',  'p',  'b',  0x00, 0x00,
        0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x09, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        's',  'u',  'b',  'm',  'i',  't',  '-',  'v',
        '1',  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x0f, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        't',  'h',  'r',  'e',  'a',  'd',  'e',  'd',
        '-',  's',  'u',  'b',  'm',  'i',  't',  0x00,
        0x18, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    };

    ASSERT_EQ(encoded.size(), expected.size());
    EXPECT_TRUE(std::ranges::equal(encoded, expected));
}

TEST(PersistentBuilderProtocol, acceptedGoldenFrame)
{
    auto encoded = encodePersistentBuilderMessage(PersistentBuildAccepted{.requestId = 7});

    const std::array<unsigned char, 40> expected{
        0x06, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        'n',  'i',  'x',  '-',  'p',  'b',  0x00, 0x00,
        0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x06, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x07, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    };

    ASSERT_EQ(encoded.size(), expected.size());
    EXPECT_TRUE(std::ranges::equal(encoded, expected));
}

TEST(PersistentBuilderProtocol, completedGoldenFrame)
{
    auto encoded = encodePersistentBuilderMessage(
        PersistentBuildCompleted{.requestId = 7, .exitStatus = 0, .diagnostic = ""});

    const std::array<unsigned char, 56> expected{
        0x06, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        'n',  'i',  'x',  '-',  'p',  'b',  0x00, 0x00,
        0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x07, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x07, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    };

    ASSERT_EQ(encoded.size(), expected.size());
    EXPECT_TRUE(std::ranges::equal(encoded, expected));
}

TEST(PersistentBuilderProtocol, cancelGoldenFrame)
{
    auto encoded = encodePersistentBuilderMessage(PersistentBuildCancel{.requestId = 7});

    const std::array<unsigned char, 40> expected{
        0x06, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        'n',  'i',  'x',  '-',  'p',  'b',  0x00, 0x00,
        0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x07, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    };

    ASSERT_EQ(encoded.size(), expected.size());
    EXPECT_TRUE(std::ranges::equal(encoded, expected));
}

TEST(PersistentBuilderProtocol, roundTripsEveryMessage)
{
    std::vector<PersistentBuilderMessage> messages{
        PersistentBuilderHello{.protocol = "fork-v1", .executionModel = "fork", .maxParallelRequests = 24},
        PersistentBuildRequest{
            .requestId = 9,
            .derivationName = "edge-7",
            .outputName = "out",
            .argv = {"/nix/store/test/bin/nix-ninja", "build-edge"},
            .environment = {{"A", "1"}, {"B", "two"}},
            .cwd = "/build",
            .inputPaths = {"/nix/store/input"},
            .scratchOutputs = {{"out", "/tmp/out"}},
            .topTmpDir = "/tmp/nix-build-edge-7.drv-0",
            .tmpDirInSandbox = "/build",
            .storeDir = "/nix/store",
            .realStoreDir = "/private/nix/store",
            .system = "x86_64-linux",
        },
        PersistentBuildStarted{.requestId = 9, .pid = 1234},
        PersistentBuilderError{.requestId = 9, .message = "unsupported request"},
        PersistentBuilderShutdown{},
        PersistentBuildAccepted{.requestId = 9},
        PersistentBuildCompleted{.requestId = 9, .exitStatus = 0, .diagnostic = ""},
        PersistentBuildCancel{.requestId = 9},
    };

    for (auto & message : messages) {
        auto encoded = encodePersistentBuilderMessage(message);
        std::vector<AutoCloseFD> descriptors;
        if (std::holds_alternative<PersistentBuildRequest>(message))
            descriptors.emplace_back(open("/dev/null", O_RDONLY | O_CLOEXEC));
        EXPECT_EQ(decodePersistentBuilderMessage(encoded, std::move(descriptors)).message, message);
    }
}

TEST(PersistentBuilderProtocol, passesOneOrTwoBuildDescriptors)
{
    int sockets[2];
    ASSERT_EQ(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sockets), 0);
    AutoCloseFD sender{sockets[0]};
    AutoCloseFD receiver{sockets[1]};
    AutoCloseFD nullFd{open("/dev/null", O_RDONLY | O_CLOEXEC)};
    ASSERT_NE(nullFd.get(), -1);

    PersistentBuildRequest request{
        .requestId = 1,
        .derivationName = "edge-7",
        .outputName = "out",
        .argv = {"/nix/store/test/bin/nix-ninja", "build-edge"},
        .cwd = "/build",
    };
    std::array<Descriptor, 1> oneDescriptor{nullFd.get()};
    sendPersistentBuilderMessage(sender.get(), request, oneDescriptor);

    auto received = recvPersistentBuilderMessage(receiver.get());
    ASSERT_EQ(received.message, PersistentBuilderMessage{request});
    ASSERT_EQ(received.descriptors.size(), 1);
    EXPECT_NE(fcntl(received.descriptors.front().get(), F_GETFD), -1);
    EXPECT_NE(fcntl(received.descriptors.front().get(), F_GETFD) & FD_CLOEXEC, 0);

    std::array<Descriptor, 2> twoDescriptors{nullFd.get(), nullFd.get()};
    sendPersistentBuilderMessage(sender.get(), request, twoDescriptors);

    received = recvPersistentBuilderMessage(receiver.get());
    ASSERT_EQ(received.message, PersistentBuilderMessage{request});
    ASSERT_EQ(received.descriptors.size(), 2);
}

TEST(PersistentBuilderProtocol, rejectsZeroOrThreeBuildDescriptors)
{
    PersistentBuildRequest request{
        .requestId = 1,
        .derivationName = "edge-7",
        .outputName = "out",
        .argv = {"nix-ninja", "build-edge"},
        .cwd = "/build",
    };
    auto encoded = encodePersistentBuilderMessage(request);

    EXPECT_THROW(decodePersistentBuilderMessage(encoded, {}), PersistentBuilderProtocolError);

    AutoCloseFD first{open("/dev/null", O_RDONLY | O_CLOEXEC)};
    AutoCloseFD second{open("/dev/null", O_RDONLY | O_CLOEXEC)};
    AutoCloseFD third{open("/dev/null", O_RDONLY | O_CLOEXEC)};
    std::vector<AutoCloseFD> descriptors;
    descriptors.emplace_back(dup(first.get()));
    descriptors.emplace_back(dup(second.get()));
    descriptors.emplace_back(dup(third.get()));
    EXPECT_THROW(decodePersistentBuilderMessage(encoded, std::move(descriptors)), PersistentBuilderProtocolError);
}

TEST(PersistentBuilderProtocol, rejectsDescriptorsOnNonBuildMessages)
{
    auto encoded = encodePersistentBuilderMessage(PersistentBuilderShutdown{});
    AutoCloseFD nullFd{open("/dev/null", O_RDONLY | O_CLOEXEC)};
    std::vector<AutoCloseFD> descriptors;
    descriptors.emplace_back(dup(nullFd.get()));
    EXPECT_THROW(decodePersistentBuilderMessage(encoded, std::move(descriptors)), PersistentBuilderProtocolError);
}

TEST(PersistentBuilderProtocol, rejectsTrailingBytes)
{
    auto encoded = encodePersistentBuilderMessage(PersistentBuildStarted{.requestId = 1, .pid = 2});
    encoded.push_back('\0');
    EXPECT_THROW(decodePersistentBuilderMessage(encoded, {}), PersistentBuilderProtocolError);
}

TEST(PersistentBuilderProtocol, rejectsDuplicateEnvironmentAndOutputNames)
{
    PersistentBuildRequest duplicateEnvironment{
        .requestId = 1,
        .argv = {"nix-ninja", "build-edge"},
        .environment = {{"A", "1"}, {"A", "2"}},
        .cwd = "/build",
    };
    EXPECT_THROW(encodePersistentBuilderMessage(duplicateEnvironment), PersistentBuilderProtocolError);

    PersistentBuildRequest duplicateOutputs{
        .requestId = 2,
        .argv = {"nix-ninja", "build-edge"},
        .cwd = "/build",
        .scratchOutputs = {{"out", "/tmp/one"}, {"out", "/tmp/two"}},
    };
    EXPECT_THROW(encodePersistentBuilderMessage(duplicateOutputs), PersistentBuilderProtocolError);
}

TEST(PersistentBuilderProtocol, enforcesStringAndPacketBounds)
{
    PersistentBuilderError longString{
        .requestId = 1,
        .message = std::string(persistentBuilderMaxStringSize + 1, 'x'),
    };
    EXPECT_THROW(encodePersistentBuilderMessage(longString), PersistentBuilderProtocolError);

    std::string oversized(persistentBuilderMaxPacketSize + 1, '\0');
    EXPECT_THROW(decodePersistentBuilderMessage(oversized, {}), PersistentBuilderProtocolError);
}

} // namespace nix
