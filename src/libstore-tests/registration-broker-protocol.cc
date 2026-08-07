#include <gtest/gtest.h>

#include <array>
#include <limits>

#include "nix/store/registration-broker-protocol.hh"
#include "nix/store/tests/protocol.hh"

namespace nix {

namespace {

StorePath path(std::string_view name)
{
    return StorePath{"g1w7hy3qg1w7hy3qg1w7hy3qg1w7hy3q-" + std::string(name)};
}

Signature signature(std::string keyName)
{
    return {.keyName = std::move(keyName), .sig = std::string(64, '\0')};
}

ValidPathInfo pathInfo(std::string_view name)
{
    return ValidPathInfo{path(name), UnkeyedValidPathInfo{"/nix/store", Hash::dummy}};
}

void expectCollectionBound(Error & error)
{
    EXPECT_THAT(error.what(), ::testing::HasSubstr("collection is too large"));
}

class RegistrationBrokerProtocolTest : public LibStoreTest
{
protected:
    std::string storeDir = "/nix/store";
    StoreDirConfig store{storeDir};

    template<typename T>
    T roundTripRequest(uint64_t requestId, const T & request)
    {
        auto frame = makeRegistrationBrokerRequest(store, requestId, request);
        StringSink sink;
        writeRegistrationBrokerFrame(sink, frame);
        StringSource source{sink.s};
        return std::get<T>(readRegistrationBrokerRequest(store, readRegistrationBrokerFrame(source)));
    }

    template<typename T>
    T roundTripResponse(uint64_t requestId, RegistrationBrokerOp operation, const T & response)
    {
        auto frame = makeRegistrationBrokerResponse(store, requestId, operation, response);
        StringSink sink;
        writeRegistrationBrokerFrame(sink, frame);
        StringSource source{sink.s};
        return std::get<T>(readRegistrationBrokerResponse(store, readRegistrationBrokerFrame(source)));
    }
};

TEST_F(RegistrationBrokerProtocolTest, barrier_request_round_trips_target_sequence)
{
    EXPECT_EQ(roundTripRequest(13, RegistrationBrokerBarrier{27}).target, 27);
}

TEST_F(RegistrationBrokerProtocolTest, begin_maintenance_request_round_trips_kind)
{
    EXPECT_EQ(
        roundTripRequest(14, RegistrationBrokerBeginMaintenance{MaintenanceKind::VerifyStore}).kind,
        MaintenanceKind::VerifyStore);
}

TEST_F(RegistrationBrokerProtocolTest, response_envelope_round_trips_error_status_and_message)
{
    auto decoded = roundTripResponse(
        19,
        RegistrationBrokerOp::AddSignatures,
        RegistrationBrokerErrorResponse{.status = 73, .message = "signature admission rejected"});

    EXPECT_EQ(decoded.status, 73);
    EXPECT_EQ(decoded.message, "signature admission rejected");
}

TEST_F(RegistrationBrokerProtocolTest, round_trips_every_request_type)
{
    PreparedPathRegistrationGroup group{
        .paths = {{.info = pathInfo("path"), .disposition = PathRegistrationDisposition::Insert}},
        .estimatedBytes = 4,
    };
    PreparedRealisationBatch batch{
        .realisations = {Realisation{UnkeyedRealisation{.outPath = path("output")}, {path("drv.drv"), "out"}}},
        .pathPrerequisites = {{{path("path"), "out"}, 2}},
        .estimatedBytes = 5,
    };
    AddSignaturesCommand signatures{.path = path("path"), .signatures = {signature("key")}, .estimatedBytes = 6};

    EXPECT_EQ(
        roundTripRequest(
            1,
            RegistrationBrokerHandshake{
                .version = registrationBrokerProtocolVersion,
                .storeDir = "/nix/store",
                .stateDir = "/nix/var/nix",
                .cookie = "cookie",
                .epoch = 7,
            }),
        (RegistrationBrokerHandshake{
            .version = registrationBrokerProtocolVersion,
            .storeDir = "/nix/store",
            .stateDir = "/nix/var/nix",
            .cookie = "cookie",
            .epoch = 7,
        }));
    auto decodedGroup = roundTripRequest(2, RegistrationBrokerAcceptPathRegistrationGroup{group}).group;
    ASSERT_EQ(decodedGroup.paths.size(), 1);
    EXPECT_EQ(decodedGroup.paths[0].info, group.paths[0].info);
    EXPECT_EQ(decodedGroup.paths[0].disposition, group.paths[0].disposition);
    EXPECT_EQ(decodedGroup.estimatedBytes, group.estimatedBytes);

    auto decodedBatch = roundTripRequest(3, RegistrationBrokerAcceptRealisationBatch{batch}).batch;
    EXPECT_EQ(decodedBatch.realisations, batch.realisations);
    EXPECT_EQ(decodedBatch.pathPrerequisites, batch.pathPrerequisites);
    EXPECT_EQ(decodedBatch.estimatedBytes, batch.estimatedBytes);

    auto decodedSignatures = roundTripRequest(4, RegistrationBrokerAddSignatures{signatures}).command;
    EXPECT_EQ(decodedSignatures.path, signatures.path);
    EXPECT_EQ(decodedSignatures.signatures, signatures.signatures);
    EXPECT_EQ(decodedSignatures.estimatedBytes, signatures.estimatedBytes);
    EXPECT_EQ(roundTripRequest(5, RegistrationBrokerQueryPendingPathInfo{path("path")}).path, path("path"));
    EXPECT_EQ(roundTripRequest(6, RegistrationBrokerQueryPendingValidity{path("path")}).path, path("path"));
    EXPECT_EQ(
        roundTripRequest(7, RegistrationBrokerSnapshotPendingPaths{}), (RegistrationBrokerSnapshotPendingPaths{}));
    EXPECT_EQ(roundTripRequest(8, RegistrationBrokerSnapshotPendingReferrers{path("path")}).path, path("path"));
    EXPECT_EQ(roundTripRequest(9, RegistrationBrokerQueryPendingValidDerivers{path("path")}).path, path("path"));
    EXPECT_EQ(
        roundTripRequest(10, RegistrationBrokerQueryPendingDerivationOutputs{path("drv.drv")}).path, path("drv.drv"));
    EXPECT_EQ(
        roundTripRequest(11, RegistrationBrokerQueryPendingHashPart{"g1w7hy3qg1w7hy3qg1w7hy3qg1w7hy3q"}).hashPart,
        "g1w7hy3qg1w7hy3qg1w7hy3qg1w7hy3q");
    EXPECT_EQ(
        roundTripRequest(12, RegistrationBrokerQueryPendingRealisation{{path("drv.drv"), "out"}}).id,
        (DrvOutput{path("drv.drv"), "out"}));
    EXPECT_EQ(roundTripRequest(13, RegistrationBrokerBarrier{}), (RegistrationBrokerBarrier{}));
    EXPECT_EQ(roundTripRequest(14, RegistrationBrokerBeginMaintenance{}), (RegistrationBrokerBeginMaintenance{}));
    EXPECT_EQ(roundTripRequest(15, RegistrationBrokerEndMaintenance{99}).token, 99);
    EXPECT_EQ(roundTripRequest(16, RegistrationBrokerGetStats{}), (RegistrationBrokerGetStats{}));
    EXPECT_EQ(roundTripRequest(17, RegistrationBrokerQuiesce{}), (RegistrationBrokerQuiesce{}));
}

TEST_F(RegistrationBrokerProtocolTest, round_trips_every_response_type)
{
    EXPECT_EQ(
        roundTripResponse(1, RegistrationBrokerOp::Handshake, RegistrationBrokerHandshakeResponse{7}),
        (RegistrationBrokerHandshakeResponse{7}));
    EXPECT_EQ(
        roundTripResponse(2, RegistrationBrokerOp::AcceptPathRegistrationGroup, RegistrationBrokerAccepted{2}).sequence,
        2);
    EXPECT_EQ(
        roundTripResponse(3, RegistrationBrokerOp::AcceptRealisationBatch, RegistrationBrokerAccepted{3}).sequence, 3);
    EXPECT_EQ(roundTripResponse(4, RegistrationBrokerOp::AddSignatures, RegistrationBrokerAccepted{4}).sequence, 4);
    EXPECT_EQ(
        *roundTripResponse(5, RegistrationBrokerOp::QueryPendingPathInfo, RegistrationBrokerPathInfo{pathInfo("path")})
             .info,
        pathInfo("path"));
    EXPECT_EQ(
        roundTripResponse(6, RegistrationBrokerOp::QueryPendingValidity, RegistrationBrokerValidity{true}).valid, true);
    for (const auto operation : {
             RegistrationBrokerOp::SnapshotPendingPaths,
             RegistrationBrokerOp::SnapshotPendingReferrers,
             RegistrationBrokerOp::QueryPendingValidDerivers,
         }) {
        auto expected = RegistrationBrokerPaths{{path("path"), path("other")}, 7, 4};
        auto decoded = roundTripResponse(7, operation, expected);
        EXPECT_EQ(decoded.paths, expected.paths);
        EXPECT_EQ(decoded.epoch, expected.epoch);
        EXPECT_EQ(decoded.snapshotSequence, expected.snapshotSequence);
    }
    auto expectedOutputs =
        RegistrationBrokerDerivationOutputs{PreparedDerivationOutputs{{"out", path("output")}}, 7, 4};
    auto decodedOutputs = roundTripResponse(10, RegistrationBrokerOp::QueryPendingDerivationOutputs, expectedOutputs);
    EXPECT_EQ(decodedOutputs.outputs, expectedOutputs.outputs);
    EXPECT_EQ(decodedOutputs.epoch, expectedOutputs.epoch);
    EXPECT_EQ(decodedOutputs.snapshotSequence, expectedOutputs.snapshotSequence);
    auto expectedEmptyOutputs = RegistrationBrokerDerivationOutputs{PreparedDerivationOutputs{}, 7, 5};
    auto decodedEmptyOutputs =
        roundTripResponse(10, RegistrationBrokerOp::QueryPendingDerivationOutputs, expectedEmptyOutputs);
    ASSERT_TRUE(decodedEmptyOutputs.outputs);
    EXPECT_TRUE(decodedEmptyOutputs.outputs->empty());
    auto expectedAbsentOutputs = RegistrationBrokerDerivationOutputs{std::nullopt, 7, 6};
    auto decodedAbsentOutputs =
        roundTripResponse(10, RegistrationBrokerOp::QueryPendingDerivationOutputs, expectedAbsentOutputs);
    EXPECT_FALSE(decodedAbsentOutputs.outputs);
    EXPECT_EQ(decodedAbsentOutputs.epoch, expectedAbsentOutputs.epoch);
    EXPECT_EQ(decodedAbsentOutputs.snapshotSequence, expectedAbsentOutputs.snapshotSequence);
    EXPECT_EQ(
        *roundTripResponse(11, RegistrationBrokerOp::QueryPendingHashPart, RegistrationBrokerStorePath{path("path")})
             .path,
        path("path"));
    auto expectedRealisation = RegistrationBrokerRealisation{std::optional<Realisation>{
        Realisation{UnkeyedRealisation{.outPath = path("output")}, {path("drv.drv"), "out"}}}};
    EXPECT_EQ(
        *roundTripResponse(12, RegistrationBrokerOp::QueryPendingRealisation, expectedRealisation).realisation,
        *expectedRealisation.realisation);
    EXPECT_EQ(roundTripResponse(13, RegistrationBrokerOp::Barrier, RegistrationBrokerAccepted{13}).sequence, 13);
    EXPECT_EQ(
        roundTripResponse(14, RegistrationBrokerOp::BeginMaintenance, RegistrationBrokerMaintenanceLease{14}).token,
        14);
    EXPECT_EQ(
        roundTripResponse(15, RegistrationBrokerOp::EndMaintenance, RegistrationBrokerEmpty{}),
        (RegistrationBrokerEmpty{}));
    auto expectedStats = RegistrationBrokerStats{
        .epoch = 7,
        .lastAcceptedSequence = 6,
        .lastFlushedSequence = 5,
        .pendingCommands = 4,
        .pendingBytes = 3,
        .acceptedCommands = 20,
        .acceptedPathOperations = 40,
        .committedTransactions = 8,
        .committedCommands = 18,
        .committedPathOperations = 36,
        .committedBytes = 900,
        .maxTransactionPathOperations = 7,
        .maxTransactionBytes = 450,
        .maxPendingBytes = 1200,
        .totalDurabilityLatencyMicroseconds = 7000,
        .maxDurabilityLatencyMicroseconds = 800,
        .busyRetryCount = 2,
        .busyRetryDelayMilliseconds = 6,
        .barrierCount = 9,
        .maintenanceCount = 10,
        .fatal = true,
    };
    auto decodedStats = roundTripResponse(16, RegistrationBrokerOp::GetStats, expectedStats);
    EXPECT_EQ(decodedStats.epoch, expectedStats.epoch);
    EXPECT_EQ(decodedStats.lastAcceptedSequence, expectedStats.lastAcceptedSequence);
    EXPECT_EQ(decodedStats.lastFlushedSequence, expectedStats.lastFlushedSequence);
    EXPECT_EQ(decodedStats.pendingCommands, expectedStats.pendingCommands);
    EXPECT_EQ(decodedStats.pendingBytes, expectedStats.pendingBytes);
    EXPECT_EQ(decodedStats.acceptedCommands, expectedStats.acceptedCommands);
    EXPECT_EQ(decodedStats.acceptedPathOperations, expectedStats.acceptedPathOperations);
    EXPECT_EQ(decodedStats.committedTransactions, expectedStats.committedTransactions);
    EXPECT_EQ(decodedStats.committedCommands, expectedStats.committedCommands);
    EXPECT_EQ(decodedStats.committedPathOperations, expectedStats.committedPathOperations);
    EXPECT_EQ(decodedStats.committedBytes, expectedStats.committedBytes);
    EXPECT_EQ(decodedStats.maxTransactionPathOperations, expectedStats.maxTransactionPathOperations);
    EXPECT_EQ(decodedStats.maxTransactionBytes, expectedStats.maxTransactionBytes);
    EXPECT_EQ(decodedStats.maxPendingBytes, expectedStats.maxPendingBytes);
    EXPECT_EQ(decodedStats.totalDurabilityLatencyMicroseconds, expectedStats.totalDurabilityLatencyMicroseconds);
    EXPECT_EQ(decodedStats.maxDurabilityLatencyMicroseconds, expectedStats.maxDurabilityLatencyMicroseconds);
    EXPECT_EQ(decodedStats.busyRetryCount, expectedStats.busyRetryCount);
    EXPECT_EQ(decodedStats.busyRetryDelayMilliseconds, expectedStats.busyRetryDelayMilliseconds);
    EXPECT_EQ(decodedStats.barrierCount, expectedStats.barrierCount);
    EXPECT_EQ(decodedStats.maintenanceCount, expectedStats.maintenanceCount);
    EXPECT_EQ(decodedStats.fatal, expectedStats.fatal);
    EXPECT_EQ(
        roundTripResponse(17, RegistrationBrokerOp::Quiesce, RegistrationBrokerEmpty{}), (RegistrationBrokerEmpty{}));
}

TEST_F(RegistrationBrokerProtocolTest, rejects_invalid_version)
{
    StringSink sink;
    sink << uint64_t{24};
    sink << uint64_t{registrationBrokerProtocolVersion + 1} << uint64_t{1}
         << static_cast<uint64_t>(RegistrationBrokerOp::Barrier);
    StringSource source{sink.s};
    EXPECT_THROW(readRegistrationBrokerFrame(source), Error);
}

TEST_F(RegistrationBrokerProtocolTest, rejects_unknown_operation)
{
    StringSink sink;
    sink << uint64_t{24} << registrationBrokerProtocolVersion << uint64_t{1} << uint64_t{99};
    StringSource source{sink.s};
    EXPECT_THROW(readRegistrationBrokerFrame(source), Error);
}

TEST_F(RegistrationBrokerProtocolTest, rejects_duplicate_request_id)
{
    RegistrationBrokerRequestIdValidator validator;
    validator.accept(1);
    EXPECT_THROW(validator.accept(1), Error);
}

TEST_F(RegistrationBrokerProtocolTest, rejects_oversize_and_truncated_frames)
{
    StringSink oversize;
    oversize << (maxRegistrationBrokerFrameSize + 1);
    StringSource oversizeSource{oversize.s};
    EXPECT_THROW(readRegistrationBrokerFrame(oversizeSource), Error);

    StringSink truncated;
    truncated << uint64_t{24} << registrationBrokerProtocolVersion << uint64_t{1};
    StringSource truncatedSource{truncated.s};
    EXPECT_THROW(readRegistrationBrokerFrame(truncatedSource), Error);
}

TEST_F(RegistrationBrokerProtocolTest, rejects_trailing_and_oversized_payload_values)
{
    auto frame = makeRegistrationBrokerRequest(store, 1, RegistrationBrokerBarrier{});
    frame.payload.push_back('x');
    EXPECT_THROW(readRegistrationBrokerRequest(store, frame), Error);

    StringSink payload;
    payload << (maxRegistrationBrokerFrameSize + 1);
    RegistrationBrokerFrame oversizedString{
        .requestId = 2, .operation = RegistrationBrokerOp::QueryPendingHashPart, .payload = std::move(payload.s)};
    EXPECT_THROW(readRegistrationBrokerRequest(store, oversizedString), Error);
}

TEST_F(RegistrationBrokerProtocolTest, rejects_oversized_collection_lengths_before_decoding_values)
{
    StringSink oversizedVector;
    oversizedVector << (maxRegistrationBrokerFrameSize + 1);
    EXPECT_THROW(
        readRegistrationBrokerRequest(
            store,
            {.requestId = 1,
             .operation = RegistrationBrokerOp::AcceptPathRegistrationGroup,
             .payload = std::move(oversizedVector.s)}),
        Error);

    StringSink oversizedMap;
    oversizedMap << uint64_t{0} << (maxRegistrationBrokerFrameSize + 1);
    EXPECT_THROW(
        readRegistrationBrokerRequest(
            store,
            {.requestId = 2,
             .operation = RegistrationBrokerOp::AcceptRealisationBatch,
             .payload = std::move(oversizedMap.s)}),
        Error);
}

TEST_F(RegistrationBrokerProtocolTest, rejects_unbounded_nested_store_path_string)
{
    StringSink payload;
    payload << std::numeric_limits<uint64_t>::max();

    EXPECT_THROW(
        readRegistrationBrokerRequest(
            store,
            {.requestId = 1, .operation = RegistrationBrokerOp::QueryPendingValidity, .payload = std::move(payload.s)}),
        Error);
}

TEST_F(RegistrationBrokerProtocolTest, rejects_unbounded_nested_path_info_collection)
{
    StringSink payload;
    payload << uint64_t{1};
    payload << store.printStorePath(path("path"));
    payload << std::string{};
    payload << Hash::dummy.to_string(HashFormat::Base16, false);
    payload << std::numeric_limits<uint64_t>::max();

    try {
        (void) readRegistrationBrokerRequest(
            store,
            {.requestId = 1,
             .operation = RegistrationBrokerOp::AcceptPathRegistrationGroup,
             .payload = std::move(payload.s)});
        FAIL() << "expected malformed nested collection to be rejected";
    } catch (Error & error) {
        expectCollectionBound(error);
    }
}

TEST_F(RegistrationBrokerProtocolTest, rejects_response_types_that_do_not_match_the_operation)
{
    std::array<RegistrationBrokerResponse, 11> responses{
        RegistrationBrokerHandshakeResponse{},
        RegistrationBrokerAccepted{},
        RegistrationBrokerPathInfo{},
        RegistrationBrokerValidity{},
        RegistrationBrokerPaths{},
        RegistrationBrokerDerivationOutputs{},
        RegistrationBrokerStorePath{},
        RegistrationBrokerRealisation{},
        RegistrationBrokerMaintenanceLease{},
        RegistrationBrokerStats{},
        RegistrationBrokerEmpty{},
    };
    constexpr std::array expectedResponseIndexes{
        size_t{0},  // Handshake
        size_t{1},  // AcceptPathRegistrationGroup
        size_t{1},  // AcceptRealisationBatch
        size_t{1},  // AddSignatures
        size_t{2},  // QueryPendingPathInfo
        size_t{3},  // QueryPendingValidity
        size_t{4},  // SnapshotPendingPaths
        size_t{4},  // SnapshotPendingReferrers
        size_t{4},  // QueryPendingValidDerivers
        size_t{5},  // QueryPendingDerivationOutputs
        size_t{6},  // QueryPendingHashPart
        size_t{7},  // QueryPendingRealisation
        size_t{1},  // Barrier
        size_t{8},  // BeginMaintenance
        size_t{10}, // EndMaintenance
        size_t{9},  // GetStats
        size_t{10}, // Quiesce
    };

    for (uint64_t operation = 1; operation <= 17; ++operation) {
        auto op = static_cast<RegistrationBrokerOp>(operation);
        for (size_t responseIndex = 0; responseIndex < responses.size(); ++responseIndex) {
            if (responseIndex == expectedResponseIndexes[operation - 1]) {
                EXPECT_NO_THROW(makeRegistrationBrokerResponse(store, 1, op, responses[responseIndex]));
            } else {
                EXPECT_THROW(makeRegistrationBrokerResponse(store, 1, op, responses[responseIndex]), Error)
                    << "operation " << operation << ", response " << responseIndex;
            }
        }
    }
}

TEST_F(RegistrationBrokerProtocolTest, frames_use_literal_version_two_operation_numbers)
{
    for (uint64_t operation = 1; operation <= 17; ++operation) {
        StringSink encoded;
        writeRegistrationBrokerFrame(
            encoded, {.requestId = 42, .operation = static_cast<RegistrationBrokerOp>(operation), .payload = "x"});

        StringSink expected;
        expected << uint64_t{25} << uint64_t{2} << uint64_t{42} << operation;
        expected("x");
        EXPECT_EQ(encoded.s, expected.s) << "operation " << operation;
    }
}

TEST_F(RegistrationBrokerProtocolTest, rejects_truncated_typed_payload_and_trailing_response_payload)
{
    auto truncatedRequest = makeRegistrationBrokerRequest(store, 1, RegistrationBrokerQueryPendingHashPart{"abc"});
    truncatedRequest.payload.pop_back();
    EXPECT_THROW(readRegistrationBrokerRequest(store, truncatedRequest), Error);

    auto trailingResponse =
        makeRegistrationBrokerResponse(store, 2, RegistrationBrokerOp::GetStats, RegistrationBrokerStats{});
    trailingResponse.payload.push_back('x');
    EXPECT_THROW(readRegistrationBrokerResponse(store, trailingResponse), Error);
}

TEST_F(RegistrationBrokerProtocolTest, rejects_invalid_derivation_outputs_presence_byte)
{
    StringSink payload;
    payload << uint64_t{0} << uint8_t{2};
    EXPECT_THROW(
        readRegistrationBrokerResponse(
            store,
            {.requestId = 1,
             .operation = RegistrationBrokerOp::QueryPendingDerivationOutputs,
             .payload = std::move(payload.s)}),
        Error);
}

} // namespace

} // namespace nix
