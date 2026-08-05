#include <gtest/gtest.h>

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
    EXPECT_EQ(roundTripRequest(2, RegistrationBrokerAcceptPathRegistrationGroup{group}).group.paths.size(), 1);
    EXPECT_EQ(roundTripRequest(3, RegistrationBrokerAcceptRealisationBatch{batch}).batch.realisations.size(), 1);
    EXPECT_EQ(
        roundTripRequest(4, RegistrationBrokerAddSignatures{signatures}).command.signatures, signatures.signatures);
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
    EXPECT_EQ(
        roundTripResponse(7, RegistrationBrokerOp::SnapshotPendingPaths, RegistrationBrokerPaths{{path("path")}, 7, 4})
            .paths,
        (StorePathSet{path("path")}));
    EXPECT_EQ(
        roundTripResponse(
            8, RegistrationBrokerOp::SnapshotPendingReferrers, RegistrationBrokerPaths{{path("referrer")}, 7, 4})
            .paths,
        (StorePathSet{path("referrer")}));
    EXPECT_EQ(
        roundTripResponse(
            9, RegistrationBrokerOp::QueryPendingValidDerivers, RegistrationBrokerPaths{{path("drv.drv")}, 7, 4})
            .paths,
        (StorePathSet{path("drv.drv")}));
    EXPECT_EQ(
        roundTripResponse(
            10,
            RegistrationBrokerOp::QueryPendingDerivationOutputs,
            RegistrationBrokerDerivationOutputs{{{"out", path("output")}}, 7, 4})
            .outputs,
        (PreparedDerivationOutputs{{"out", path("output")}}));
    EXPECT_EQ(
        *roundTripResponse(11, RegistrationBrokerOp::QueryPendingHashPart, RegistrationBrokerStorePath{path("path")})
             .path,
        path("path"));
    EXPECT_EQ(
        roundTripResponse(
            12,
            RegistrationBrokerOp::QueryPendingRealisation,
            RegistrationBrokerRealisation{std::optional<Realisation>{
                Realisation{UnkeyedRealisation{.outPath = path("output")}, {path("drv.drv"), "out"}}}})
            .realisation->outPath,
        path("output"));
    EXPECT_EQ(roundTripResponse(13, RegistrationBrokerOp::Barrier, RegistrationBrokerAccepted{13}).sequence, 13);
    EXPECT_EQ(
        roundTripResponse(14, RegistrationBrokerOp::BeginMaintenance, RegistrationBrokerMaintenanceLease{14}).token,
        14);
    EXPECT_EQ(
        roundTripResponse(15, RegistrationBrokerOp::EndMaintenance, RegistrationBrokerEmpty{}),
        (RegistrationBrokerEmpty{}));
    EXPECT_EQ(
        roundTripResponse(
            16,
            RegistrationBrokerOp::GetStats,
            RegistrationBrokerStats{
                .epoch = 7,
                .lastAcceptedSequence = 6,
                .lastFlushedSequence = 5,
                .pendingCommands = 4,
                .pendingBytes = 3})
            .pendingBytes,
        3);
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

} // namespace

} // namespace nix
