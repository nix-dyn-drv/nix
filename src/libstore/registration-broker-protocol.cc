#include "nix/store/registration-broker-protocol.hh"

#include <limits>

#include "nix/store/worker-protocol.hh"
#include "nix/store/worker-protocol-impl.hh"

namespace nix {

namespace {

const WorkerProto::Version workerVersion{
    .number = {1, 38},
    .features = {std::string{WorkerProto::featureRealisationWithPath}},
};

constexpr uint64_t maxCollectionSize = maxRegistrationBrokerFrameSize;

struct FrameSizeExceeded
{};

struct FrameSizeSink : Sink
{
    uint64_t bytes = 0;
    uint64_t maximum = maxRegistrationBrokerFrameSize;

    explicit FrameSizeSink(uint64_t maximum = maxRegistrationBrokerFrameSize)
        : maximum{maximum}
    {
    }

    void operator()(std::string_view data) override
    {
        if (bytes > maximum || data.size() > maximum - bytes)
            throw FrameSizeExceeded{};
        bytes += data.size();
    }
};

bool isKnownOperation(uint64_t operation)
{
    return operation >= static_cast<uint64_t>(RegistrationBrokerOp::Handshake)
           && operation <= static_cast<uint64_t>(RegistrationBrokerOp::Quiesce);
}

RegistrationBrokerOp readOperation(Source & source)
{
    auto operation = readNum<uint64_t>(source);
    if (!isKnownOperation(operation))
        throw Error("unknown registration broker operation %d", operation);
    return static_cast<RegistrationBrokerOp>(operation);
}

MaintenanceKind readMaintenanceKind(Source & source)
{
    auto kind = readNum<uint64_t>(source);
    if (kind > static_cast<uint64_t>(MaintenanceKind::DeleteBuildTrace))
        throw Error("unknown registration broker maintenance kind %d", kind);
    return static_cast<MaintenanceKind>(kind);
}

size_t remaining(const StringSource & source)
{
    return source.s.size() - source.pos;
}

size_t readBoundedLength(StringSource & source, uint64_t maximum, const char * description)
{
    auto length = readNum<uint64_t>(source);
    auto padding = (8 - length % 8) % 8;
    if (length > maximum || length > std::numeric_limits<size_t>::max() || length > remaining(source)
        || padding > remaining(source) - length)
        throw Error("registration broker %s is too large or truncated", description);
    return static_cast<size_t>(length);
}

uint64_t readCount(StringSource & source)
{
    auto count = readNum<uint64_t>(source);
    if (count > maxCollectionSize || count > std::numeric_limits<size_t>::max() || count > remaining(source))
        throw Error("registration broker collection is too large");
    return count;
}

std::string readBoundedString(StringSource & source)
{
    auto length = readBoundedLength(source, maxRegistrationBrokerFrameSize, "string");
    std::string result(length, '\0');
    source(result.data(), result.size());
    readPadding(length, source);
    return result;
}

template<typename T>
void writeVector(const StoreDirConfig & store, Sink & sink, const std::vector<T> & values)
{
    if (values.size() > maxCollectionSize)
        throw Error("registration broker collection is too large");
    sink << values.size();
    for (const auto & value : values)
        WorkerProto::write(store, {.to = sink, .version = workerVersion}, value);
}

StorePath readPath(const StoreDirConfig & store, StringSource & source)
{
    return store.parseStorePath(readBoundedString(source));
}

template<typename T>
void writeSet(const StoreDirConfig & store, Sink & sink, const std::set<T> & values)
{
    if (values.size() > maxCollectionSize)
        throw Error("registration broker collection is too large");
    sink << values.size();
    for (const auto & value : values)
        WorkerProto::write(store, {.to = sink, .version = workerVersion}, value);
}

Signature readSignature(StringSource & source)
{
    return Signature::parse(readBoundedString(source));
}

template<typename K, typename V>
void writeMap(const StoreDirConfig & store, Sink & sink, const std::map<K, V> & values)
{
    if (values.size() > maxCollectionSize)
        throw Error("registration broker collection is too large");
    sink << values.size();
    for (const auto & [key, value] : values) {
        WorkerProto::write(store, {.to = sink, .version = workerVersion}, key);
        WorkerProto::write(store, {.to = sink, .version = workerVersion}, value);
    }
}

StorePathSet readPathSet(const StoreDirConfig & store, StringSource & source)
{
    StorePathSet paths;
    auto count = readCount(source);
    for (uint64_t i = 0; i < count; ++i) {
        paths.insert(readPath(store, source));
    }
    return paths;
}

std::set<Signature> readSignatureSet(StringSource & source)
{
    std::set<Signature> signatures;
    auto count = readCount(source);
    for (uint64_t i = 0; i < count; ++i) {
        signatures.insert(readSignature(source));
    }
    return signatures;
}

DrvOutput readDrvOutput(const StoreDirConfig & store, StringSource & source)
{
    return {.drvPath = readPath(store, source), .outputName = readBoundedString(source)};
}

UnkeyedRealisation readUnkeyedRealisation(const StoreDirConfig & store, StringSource & source)
{
    return {.outPath = readPath(store, source), .signatures = readSignatureSet(source)};
}

Realisation readRealisation(const StoreDirConfig & store, StringSource & source)
{
    auto id = readDrvOutput(store, source);
    auto unkeyed = readUnkeyedRealisation(store, source);
    return {std::move(unkeyed), std::move(id)};
}

ValidPathInfo readValidPathInfo(const StoreDirConfig & store, StringSource & source)
{
    auto path = readPath(store, source);
    auto deriver = readBoundedString(source);
    auto narHash = Hash::parseAny(readBoundedString(source), HashAlgorithm::SHA256);
    UnkeyedValidPathInfo info(store, narHash);
    if (!deriver.empty())
        info.deriver = store.parseStorePath(deriver);
    info.references = readPathSet(store, source);
    info.registrationTime = readNum<time_t>(source);
    info.narSize = readNum<uint64_t>(source);
    auto ultimate = readNum<uint8_t>(source);
    if (ultimate > 1)
        throw Error("invalid registration broker boolean value");
    info.ultimate = ultimate;
    info.sigs = readSignatureSet(source);
    info.ca = ContentAddress::parseOpt(readBoundedString(source));
    return {std::move(path), std::move(info)};
}

std::vector<Realisation> readRealisations(const StoreDirConfig & store, StringSource & source)
{
    std::vector<Realisation> realisations;
    auto count = readCount(source);
    for (uint64_t i = 0; i < count; ++i) {
        realisations.push_back(readRealisation(store, source));
    }
    return realisations;
}

PreparedDerivationOutputs readDerivationOutputs(const StoreDirConfig & store, StringSource & source)
{
    PreparedDerivationOutputs outputs;
    auto count = readCount(source);
    for (uint64_t i = 0; i < count; ++i) {
        auto outputName = readBoundedString(source);
        auto path = readPath(store, source);
        outputs.insert_or_assign(std::move(outputName), std::move(path));
    }
    return outputs;
}

void writePath(const StoreDirConfig & store, Sink & sink, const StorePath & path)
{
    WorkerProto::write(store, {.to = sink, .version = workerVersion}, path);
}

void writeOptionalPath(const StoreDirConfig & store, Sink & sink, const std::optional<StorePath> & path)
{
    sink << uint8_t(path.has_value());
    if (path)
        writePath(store, sink, *path);
}

std::optional<StorePath> readOptionalPath(const StoreDirConfig & store, StringSource & source)
{
    switch (readNum<uint8_t>(source)) {
    case 0:
        return std::nullopt;
    case 1:
        return readPath(store, source);
    default:
        throw Error("invalid registration broker optional value");
    }
}

template<typename Range, typename GetInfo, typename GetDisposition>
void writeGroupRange(
    const StoreDirConfig & store,
    Sink & sink,
    const Range & paths,
    GetInfo getInfo,
    GetDisposition getDisposition,
    uint64_t estimatedBytes)
{
    if (paths.size() > maxCollectionSize)
        throw Error("registration broker collection is too large");
    sink << paths.size();
    for (const auto & path : paths) {
        WorkerProto::write(store, {.to = sink, .version = workerVersion}, getInfo(path));
        sink << static_cast<uint8_t>(getDisposition(path));
    }
    sink << estimatedBytes;
}

void writeGroup(const StoreDirConfig & store, Sink & sink, const PreparedPathRegistrationGroup & group)
{
    writeGroupRange(
        store,
        sink,
        group.paths,
        [](const PreparedPathRegistration & path) -> const ValidPathInfo & { return path.info; },
        [](const PreparedPathRegistration & path) { return path.disposition; },
        group.estimatedBytes);
}

PreparedPathRegistrationGroup readGroup(const StoreDirConfig & store, StringSource & source)
{
    PreparedPathRegistrationGroup group;
    auto count = readCount(source);
    for (uint64_t i = 0; i < count; ++i) {
        auto info = readValidPathInfo(store, source);
        auto disposition = readNum<uint8_t>(source);
        switch (static_cast<PathRegistrationDisposition>(disposition)) {
        case PathRegistrationDisposition::Insert:
        case PathRegistrationDisposition::Update:
            group.paths.push_back(
                {.info = std::move(info), .disposition = static_cast<PathRegistrationDisposition>(disposition)});
            break;
        default:
            throw Error("invalid registration broker path registration disposition");
        }
    }
    group.estimatedBytes = readNum<uint64_t>(source);
    return group;
}

void writeBatchFields(
    const StoreDirConfig & store,
    Sink & sink,
    const std::vector<Realisation> & realisations,
    const std::map<DrvOutput, BrokerSequence> & pathPrerequisites,
    uint64_t estimatedBytes)
{
    writeVector(store, sink, realisations);
    if (pathPrerequisites.size() > maxCollectionSize)
        throw Error("registration broker collection is too large");
    sink << pathPrerequisites.size();
    for (const auto & [path, sequence] : pathPrerequisites) {
        WorkerProto::write(store, {.to = sink, .version = workerVersion}, path);
        sink << sequence;
    }
    sink << estimatedBytes;
}

void writeBatch(const StoreDirConfig & store, Sink & sink, const PreparedRealisationBatch & batch)
{
    writeBatchFields(store, sink, batch.realisations, batch.pathPrerequisites, batch.estimatedBytes);
}

PreparedRealisationBatch readBatch(const StoreDirConfig & store, StringSource & source)
{
    PreparedRealisationBatch batch{.realisations = readRealisations(store, source)};
    auto count = readCount(source);
    for (uint64_t i = 0; i < count; ++i) {
        auto path = readDrvOutput(store, source);
        batch.pathPrerequisites.insert_or_assign(std::move(path), readNum<uint64_t>(source));
    }
    batch.estimatedBytes = readNum<uint64_t>(source);
    return batch;
}

void writeSignatureFields(
    const StoreDirConfig & store,
    Sink & sink,
    const StorePath & path,
    const std::set<Signature> & signatures,
    uint64_t estimatedBytes)
{
    writePath(store, sink, path);
    writeSet(store, sink, signatures);
    sink << estimatedBytes;
}

void writeSignatures(const StoreDirConfig & store, Sink & sink, const AddSignaturesCommand & command)
{
    writeSignatureFields(store, sink, command.path, command.signatures, command.estimatedBytes);
}

AddSignaturesCommand readSignatures(const StoreDirConfig & store, StringSource & source)
{
    return {
        .path = readPath(store, source),
        .signatures = readSignatureSet(source),
        .estimatedBytes = readNum<uint64_t>(source),
    };
}

RegistrationBrokerOp requestOperation(const RegistrationBrokerRequest & request)
{
    return std::visit(
        []<typename T>(const T &) {
            if constexpr (std::is_same_v<T, RegistrationBrokerHandshake>)
                return RegistrationBrokerOp::Handshake;
            else if constexpr (std::is_same_v<T, RegistrationBrokerAcceptPathRegistrationGroup>)
                return RegistrationBrokerOp::AcceptPathRegistrationGroup;
            else if constexpr (std::is_same_v<T, RegistrationBrokerAcceptRealisationBatch>)
                return RegistrationBrokerOp::AcceptRealisationBatch;
            else if constexpr (std::is_same_v<T, RegistrationBrokerAddSignatures>)
                return RegistrationBrokerOp::AddSignatures;
            else if constexpr (std::is_same_v<T, RegistrationBrokerQueryPendingPathInfo>)
                return RegistrationBrokerOp::QueryPendingPathInfo;
            else if constexpr (std::is_same_v<T, RegistrationBrokerQueryPendingValidity>)
                return RegistrationBrokerOp::QueryPendingValidity;
            else if constexpr (std::is_same_v<T, RegistrationBrokerSnapshotPendingPaths>)
                return RegistrationBrokerOp::SnapshotPendingPaths;
            else if constexpr (std::is_same_v<T, RegistrationBrokerSnapshotPendingReferrers>)
                return RegistrationBrokerOp::SnapshotPendingReferrers;
            else if constexpr (std::is_same_v<T, RegistrationBrokerQueryPendingValidDerivers>)
                return RegistrationBrokerOp::QueryPendingValidDerivers;
            else if constexpr (std::is_same_v<T, RegistrationBrokerQueryPendingDerivationOutputs>)
                return RegistrationBrokerOp::QueryPendingDerivationOutputs;
            else if constexpr (std::is_same_v<T, RegistrationBrokerQueryPendingHashPart>)
                return RegistrationBrokerOp::QueryPendingHashPart;
            else if constexpr (std::is_same_v<T, RegistrationBrokerQueryPendingRealisation>)
                return RegistrationBrokerOp::QueryPendingRealisation;
            else if constexpr (std::is_same_v<T, RegistrationBrokerBarrier>)
                return RegistrationBrokerOp::Barrier;
            else if constexpr (std::is_same_v<T, RegistrationBrokerBeginMaintenance>)
                return RegistrationBrokerOp::BeginMaintenance;
            else if constexpr (std::is_same_v<T, RegistrationBrokerEndMaintenance>)
                return RegistrationBrokerOp::EndMaintenance;
            else if constexpr (std::is_same_v<T, RegistrationBrokerGetStats>)
                return RegistrationBrokerOp::GetStats;
            else
                return RegistrationBrokerOp::Quiesce;
        },
        request);
}

bool responseMatchesOperation(RegistrationBrokerOp operation, const RegistrationBrokerResponse & response)
{
    return std::visit(
        [operation]<typename T>(const T &) {
            if constexpr (std::is_same_v<T, RegistrationBrokerErrorResponse>)
                return true;
            else if constexpr (std::is_same_v<T, RegistrationBrokerHandshakeResponse>)
                return operation == RegistrationBrokerOp::Handshake;
            else if constexpr (std::is_same_v<T, RegistrationBrokerAccepted>)
                return operation == RegistrationBrokerOp::AcceptPathRegistrationGroup
                       || operation == RegistrationBrokerOp::AcceptRealisationBatch
                       || operation == RegistrationBrokerOp::AddSignatures
                       || operation == RegistrationBrokerOp::Barrier;
            else if constexpr (std::is_same_v<T, RegistrationBrokerPathInfo>)
                return operation == RegistrationBrokerOp::QueryPendingPathInfo;
            else if constexpr (std::is_same_v<T, RegistrationBrokerValidity>)
                return operation == RegistrationBrokerOp::QueryPendingValidity;
            else if constexpr (std::is_same_v<T, RegistrationBrokerPaths>)
                return operation == RegistrationBrokerOp::SnapshotPendingPaths
                       || operation == RegistrationBrokerOp::SnapshotPendingReferrers
                       || operation == RegistrationBrokerOp::QueryPendingValidDerivers;
            else if constexpr (std::is_same_v<T, RegistrationBrokerDerivationOutputs>)
                return operation == RegistrationBrokerOp::QueryPendingDerivationOutputs;
            else if constexpr (std::is_same_v<T, RegistrationBrokerStorePath>)
                return operation == RegistrationBrokerOp::QueryPendingHashPart;
            else if constexpr (std::is_same_v<T, RegistrationBrokerRealisation>)
                return operation == RegistrationBrokerOp::QueryPendingRealisation;
            else if constexpr (std::is_same_v<T, RegistrationBrokerMaintenanceLease>)
                return operation == RegistrationBrokerOp::BeginMaintenance;
            else if constexpr (std::is_same_v<T, RegistrationBrokerStats>)
                return operation == RegistrationBrokerOp::GetStats;
            else
                return operation == RegistrationBrokerOp::EndMaintenance || operation == RegistrationBrokerOp::Quiesce;
        },
        response);
}

void writeRequestPayload(const StoreDirConfig & store, Sink & sink, const RegistrationBrokerRequest & request)
{
    std::visit(
        [&](const auto & value) {
            using T = std::decay_t<decltype(value)>;
            if constexpr (std::is_same_v<T, RegistrationBrokerHandshake>) {
                sink << value.version << value.storeDir << value.stateDir << value.cookie << value.epoch;
            } else if constexpr (std::is_same_v<T, RegistrationBrokerAcceptPathRegistrationGroup>) {
                writeGroup(store, sink, value.group);
            } else if constexpr (std::is_same_v<T, RegistrationBrokerAcceptRealisationBatch>) {
                writeBatch(store, sink, value.batch);
            } else if constexpr (std::is_same_v<T, RegistrationBrokerAddSignatures>) {
                writeSignatures(store, sink, value.command);
            } else if constexpr (std::is_same_v<T, RegistrationBrokerQueryPendingHashPart>) {
                if (value.hashPart.size() > maxRegistrationBrokerFrameSize)
                    throw Error("registration broker string is too large");
                sink << value.hashPart;
            } else if constexpr (std::is_same_v<T, RegistrationBrokerQueryPendingRealisation>) {
                WorkerProto::write(store, {.to = sink, .version = workerVersion}, value.id);
            } else if constexpr (std::is_same_v<T, RegistrationBrokerBarrier>) {
                sink << value.target;
            } else if constexpr (std::is_same_v<T, RegistrationBrokerBeginMaintenance>) {
                sink << static_cast<uint64_t>(value.kind);
            } else if constexpr (std::is_same_v<T, RegistrationBrokerEndMaintenance>) {
                sink << value.token;
            } else if constexpr (
                !std::is_same_v<T, RegistrationBrokerSnapshotPendingPaths>
                && !std::is_same_v<T, RegistrationBrokerGetStats> && !std::is_same_v<T, RegistrationBrokerQuiesce>) {
                writePath(store, sink, value.path);
            }
        },
        request);
}

template<typename WritePayload>
uint64_t measureRequestBody(RegistrationBrokerOp operation, WritePayload writePayload)
{
    FrameSizeSink sink;
    try {
        sink << registrationBrokerProtocolVersion << uint64_t{0} << static_cast<uint64_t>(operation);
        writePayload(sink);
        return sink.bytes;
    } catch (FrameSizeExceeded &) {
        return maxRegistrationBrokerFrameSize + 1;
    }
}

template<typename F>
RegistrationBrokerFrame makePayload(uint64_t requestId, RegistrationBrokerOp operation, F && write)
{
    constexpr auto maximumPayloadSize = maxRegistrationBrokerFrameSize - 3 * sizeof(uint64_t);
    FrameSizeSink measured{maximumPayloadSize};
    try {
        write(measured);
    } catch (FrameSizeExceeded &) {
        throw Error("registration broker frame is too large");
    }
    StringSink payload;
    payload.s.reserve(measured.bytes);
    write(payload);
    if (payload.s.size() > maximumPayloadSize)
        throw Error("registration broker frame is too large");
    return {.requestId = requestId, .operation = operation, .payload = std::move(payload.s)};
}

void requireExhausted(const StringSource & source)
{
    if (source.pos != source.s.size())
        throw Error("trailing bytes in registration broker payload");
}

} // namespace

void RegistrationBrokerRequestIdValidator::accept(uint64_t requestId)
{
    if (requestId != nextRequestId)
        throw Error("out-of-sequence registration broker request ID %d (expected %d)", requestId, nextRequestId);
    if (nextRequestId == std::numeric_limits<uint64_t>::max())
        throw Error("registration broker request ID space exhausted");
    ++nextRequestId;
}

void writeRegistrationBrokerFrame(Sink & sink, const RegistrationBrokerFrame & frame)
{
    if (!isKnownOperation(static_cast<uint64_t>(frame.operation)))
        throw Error("unknown registration broker operation");
    if (frame.payload.size() > maxRegistrationBrokerFrameSize - 3 * sizeof(uint64_t))
        throw Error("registration broker frame is too large");

    StringSink body;
    body << registrationBrokerProtocolVersion << frame.requestId << static_cast<uint64_t>(frame.operation);
    body(frame.payload);
    sink << body.s.size();
    sink(body.s);
}

RegistrationBrokerFrame readRegistrationBrokerFrame(Source & source)
{
    auto size = readNum<uint64_t>(source);
    if (size > maxRegistrationBrokerFrameSize || size < 3 * sizeof(uint64_t))
        throw Error("invalid registration broker frame size");
    std::string body(size, '\0');
    source(body.data(), body.size());
    StringSource frameSource{body};
    if (readNum<uint64_t>(frameSource) != registrationBrokerProtocolVersion)
        throw Error("unsupported registration broker protocol version");
    auto requestId = readNum<uint64_t>(frameSource);
    auto operation = readOperation(frameSource);
    return {.requestId = requestId, .operation = operation, .payload = body.substr(frameSource.pos)};
}

RegistrationBrokerFrame makeRegistrationBrokerRequest(
    const StoreDirConfig & store, uint64_t requestId, const RegistrationBrokerRequest & request)
{
    auto operation = requestOperation(request);
    return makePayload(requestId, operation, [&](Sink & sink) { writeRequestPayload(store, sink, request); });
}

uint64_t measureRegistrationBrokerPathRegistrationFrameBody(const StoreDirConfig & store, const ValidPathInfos & infos)
{
    return measureRequestBody(RegistrationBrokerOp::AcceptPathRegistrationGroup, [&](Sink & sink) {
        writeGroupRange(
            store,
            sink,
            infos,
            [](const auto & path) -> const ValidPathInfo & { return path.second; },
            [](const auto &) { return PathRegistrationDisposition::Insert; },
            0);
    });
}

uint64_t measureRegistrationBrokerPathRegistrationFrameBody(
    const StoreDirConfig & store, const PreparedPathRegistrationGroup & group)
{
    return measureRequestBody(
        RegistrationBrokerOp::AcceptPathRegistrationGroup, [&](Sink & sink) { writeGroup(store, sink, group); });
}

uint64_t measureRegistrationBrokerRealisationFrameBody(
    const StoreDirConfig & store, const std::vector<Realisation> & realisations)
{
    return measureRequestBody(RegistrationBrokerOp::AcceptRealisationBatch, [&](Sink & sink) {
        writeBatchFields(store, sink, realisations, {}, 0);
    });
}

uint64_t
measureRegistrationBrokerRealisationFrameBody(const StoreDirConfig & store, const PreparedRealisationBatch & batch)
{
    return measureRequestBody(
        RegistrationBrokerOp::AcceptRealisationBatch, [&](Sink & sink) { writeBatch(store, sink, batch); });
}

uint64_t measureRegistrationBrokerAddSignaturesFrameBody(
    const StoreDirConfig & store, const StorePath & path, const std::set<Signature> & signatures)
{
    return measureRequestBody(RegistrationBrokerOp::AddSignatures, [&](Sink & sink) {
        writeSignatureFields(store, sink, path, signatures, 0);
    });
}

RegistrationBrokerRequest
readRegistrationBrokerRequest(const StoreDirConfig & store, const RegistrationBrokerFrame & frame)
{
    if (frame.payload.size() > maxRegistrationBrokerFrameSize - 3 * sizeof(uint64_t))
        throw Error("registration broker frame is too large");
    StringSource source{frame.payload};
    RegistrationBrokerRequest request = [&] {
        switch (frame.operation) {
        case RegistrationBrokerOp::Handshake: {
            auto version = readNum<uint64_t>(source);
            if (version != registrationBrokerProtocolVersion)
                throw Error("unsupported registration broker handshake version");
            return RegistrationBrokerRequest{RegistrationBrokerHandshake{
                version,
                readBoundedString(source),
                readBoundedString(source),
                readBoundedString(source),
                readNum<uint64_t>(source)}};
        }
        case RegistrationBrokerOp::AcceptPathRegistrationGroup:
            return RegistrationBrokerRequest{RegistrationBrokerAcceptPathRegistrationGroup{readGroup(store, source)}};
        case RegistrationBrokerOp::AcceptRealisationBatch:
            return RegistrationBrokerRequest{RegistrationBrokerAcceptRealisationBatch{readBatch(store, source)}};
        case RegistrationBrokerOp::AddSignatures:
            return RegistrationBrokerRequest{RegistrationBrokerAddSignatures{readSignatures(store, source)}};
        case RegistrationBrokerOp::QueryPendingPathInfo:
            return RegistrationBrokerRequest{RegistrationBrokerQueryPendingPathInfo{readPath(store, source)}};
        case RegistrationBrokerOp::QueryPendingValidity:
            return RegistrationBrokerRequest{RegistrationBrokerQueryPendingValidity{readPath(store, source)}};
        case RegistrationBrokerOp::SnapshotPendingPaths:
            return RegistrationBrokerRequest{RegistrationBrokerSnapshotPendingPaths{}};
        case RegistrationBrokerOp::SnapshotPendingReferrers:
            return RegistrationBrokerRequest{RegistrationBrokerSnapshotPendingReferrers{readPath(store, source)}};
        case RegistrationBrokerOp::QueryPendingValidDerivers:
            return RegistrationBrokerRequest{RegistrationBrokerQueryPendingValidDerivers{readPath(store, source)}};
        case RegistrationBrokerOp::QueryPendingDerivationOutputs:
            return RegistrationBrokerRequest{RegistrationBrokerQueryPendingDerivationOutputs{readPath(store, source)}};
        case RegistrationBrokerOp::QueryPendingHashPart:
            return RegistrationBrokerRequest{RegistrationBrokerQueryPendingHashPart{readBoundedString(source)}};
        case RegistrationBrokerOp::QueryPendingRealisation:
            return RegistrationBrokerRequest{RegistrationBrokerQueryPendingRealisation{readDrvOutput(store, source)}};
        case RegistrationBrokerOp::Barrier:
            return RegistrationBrokerRequest{RegistrationBrokerBarrier{readNum<uint64_t>(source)}};
        case RegistrationBrokerOp::BeginMaintenance:
            return RegistrationBrokerRequest{RegistrationBrokerBeginMaintenance{readMaintenanceKind(source)}};
        case RegistrationBrokerOp::EndMaintenance:
            return RegistrationBrokerRequest{RegistrationBrokerEndMaintenance{readNum<uint64_t>(source)}};
        case RegistrationBrokerOp::GetStats:
            return RegistrationBrokerRequest{RegistrationBrokerGetStats{}};
        case RegistrationBrokerOp::Quiesce:
            return RegistrationBrokerRequest{RegistrationBrokerQuiesce{}};
        }
        throw Error("unknown registration broker operation");
    }();
    requireExhausted(source);
    return request;
}

RegistrationBrokerFrame makeRegistrationBrokerResponse(
    const StoreDirConfig & store,
    uint64_t requestId,
    RegistrationBrokerOp operation,
    const RegistrationBrokerResponse & response)
{
    if (!responseMatchesOperation(operation, response))
        throw Error("registration broker response does not match operation");
    return makePayload(requestId, operation, [&](Sink & sink) {
        if (auto error = std::get_if<RegistrationBrokerErrorResponse>(&response)) {
            sink << uint64_t{1} << error->status << error->message;
            return;
        }
        sink << uint64_t{0};
        std::visit(
            [&](const auto & value) {
                using T = std::decay_t<decltype(value)>;
                if constexpr (std::is_same_v<T, RegistrationBrokerHandshakeResponse>) {
                    sink << value.epoch;
                } else if constexpr (std::is_same_v<T, RegistrationBrokerAccepted>) {
                    sink << value.sequence;
                } else if constexpr (std::is_same_v<T, RegistrationBrokerPathInfo>) {
                    sink << uint8_t(value.info.has_value());
                    if (value.info)
                        WorkerProto::write(store, {.to = sink, .version = workerVersion}, *value.info);
                } else if constexpr (std::is_same_v<T, RegistrationBrokerValidity>) {
                    sink << uint8_t(value.valid);
                } else if constexpr (std::is_same_v<T, RegistrationBrokerPaths>) {
                    writeSet(store, sink, value.paths);
                    sink << value.epoch << value.snapshotSequence;
                } else if constexpr (std::is_same_v<T, RegistrationBrokerDerivationOutputs>) {
                    sink << uint8_t(value.outputs.has_value());
                    if (value.outputs)
                        writeMap(store, sink, *value.outputs);
                    sink << value.epoch << value.snapshotSequence;
                } else if constexpr (std::is_same_v<T, RegistrationBrokerStorePath>) {
                    writeOptionalPath(store, sink, value.path);
                } else if constexpr (std::is_same_v<T, RegistrationBrokerRealisation>) {
                    sink << uint8_t(value.realisation.has_value());
                    if (value.realisation)
                        WorkerProto::write(store, {.to = sink, .version = workerVersion}, *value.realisation);
                } else if constexpr (std::is_same_v<T, RegistrationBrokerMaintenanceLease>) {
                    sink << value.token;
                } else if constexpr (std::is_same_v<T, RegistrationBrokerStats>) {
                    sink << value.epoch << value.lastAcceptedSequence << value.lastFlushedSequence
                         << value.pendingCommands << value.pendingBytes << value.acceptedCommands
                         << value.acceptedPathOperations << value.committedTransactions << value.committedCommands
                         << value.committedPathOperations << value.committedBytes << value.maxTransactionPathOperations
                         << value.maxTransactionBytes << value.maxPendingBytes
                         << value.totalDurabilityLatencyMicroseconds << value.maxDurabilityLatencyMicroseconds
                         << value.busyRetryCount << value.busyRetryDelayMilliseconds << value.barrierCount
                         << value.maintenanceCount << uint8_t(value.fatal);
                } else if constexpr (std::is_same_v<T, RegistrationBrokerErrorResponse>) {
                    unreachable();
                }
            },
            response);
    });
}

RegistrationBrokerResponse
readRegistrationBrokerResponse(const StoreDirConfig & store, const RegistrationBrokerFrame & frame)
{
    if (frame.payload.size() > maxRegistrationBrokerFrameSize - 3 * sizeof(uint64_t))
        throw Error("registration broker frame is too large");
    StringSource source{frame.payload};
    auto envelope = readNum<uint64_t>(source);
    if (envelope == 1) {
        RegistrationBrokerResponse response{RegistrationBrokerErrorResponse{
            .status = readNum<uint64_t>(source),
            .message = readBoundedString(source),
        }};
        requireExhausted(source);
        return response;
    }
    if (envelope != 0)
        throw Error("unknown registration broker response envelope %d", envelope);
    RegistrationBrokerResponse response = [&] {
        switch (frame.operation) {
        case RegistrationBrokerOp::Handshake:
            return RegistrationBrokerResponse{RegistrationBrokerHandshakeResponse{readNum<uint64_t>(source)}};
        case RegistrationBrokerOp::AcceptPathRegistrationGroup:
        case RegistrationBrokerOp::AcceptRealisationBatch:
        case RegistrationBrokerOp::AddSignatures:
        case RegistrationBrokerOp::Barrier:
            return RegistrationBrokerResponse{RegistrationBrokerAccepted{readNum<uint64_t>(source)}};
        case RegistrationBrokerOp::QueryPendingPathInfo: {
            auto present = readNum<uint8_t>(source);
            if (present > 1)
                throw Error("invalid registration broker optional value");
            return RegistrationBrokerResponse{
                RegistrationBrokerPathInfo{present ? std::optional{readValidPathInfo(store, source)} : std::nullopt}};
        }
        case RegistrationBrokerOp::QueryPendingValidity: {
            auto valid = readNum<uint8_t>(source);
            if (valid > 1)
                throw Error("invalid registration broker boolean value");
            return RegistrationBrokerResponse{RegistrationBrokerValidity{bool(valid)}};
        }
        case RegistrationBrokerOp::SnapshotPendingPaths:
        case RegistrationBrokerOp::SnapshotPendingReferrers:
        case RegistrationBrokerOp::QueryPendingValidDerivers:
            return RegistrationBrokerResponse{RegistrationBrokerPaths{
                readPathSet(store, source), readNum<uint64_t>(source), readNum<uint64_t>(source)}};
        case RegistrationBrokerOp::QueryPendingDerivationOutputs: {
            auto present = readNum<uint8_t>(source);
            if (present > 1)
                throw Error("invalid registration broker boolean value");
            std::optional<PreparedDerivationOutputs> outputs;
            if (present)
                outputs = readDerivationOutputs(store, source);
            return RegistrationBrokerResponse{RegistrationBrokerDerivationOutputs{
                std::move(outputs), readNum<uint64_t>(source), readNum<uint64_t>(source)}};
        }
        case RegistrationBrokerOp::QueryPendingHashPart:
            return RegistrationBrokerResponse{RegistrationBrokerStorePath{readOptionalPath(store, source)}};
        case RegistrationBrokerOp::QueryPendingRealisation: {
            auto present = readNum<uint8_t>(source);
            if (present > 1)
                throw Error("invalid registration broker optional value");
            return RegistrationBrokerResponse{
                RegistrationBrokerRealisation{present ? std::optional{readRealisation(store, source)} : std::nullopt}};
        }
        case RegistrationBrokerOp::BeginMaintenance:
            return RegistrationBrokerResponse{RegistrationBrokerMaintenanceLease{readNum<uint64_t>(source)}};
        case RegistrationBrokerOp::EndMaintenance:
        case RegistrationBrokerOp::Quiesce:
            return RegistrationBrokerResponse{RegistrationBrokerEmpty{}};
        case RegistrationBrokerOp::GetStats: {
            RegistrationBrokerStats stats{
                .epoch = readNum<uint64_t>(source),
                .lastAcceptedSequence = readNum<uint64_t>(source),
                .lastFlushedSequence = readNum<uint64_t>(source),
                .pendingCommands = readNum<uint64_t>(source),
                .pendingBytes = readNum<uint64_t>(source),
                .acceptedCommands = readNum<uint64_t>(source),
                .acceptedPathOperations = readNum<uint64_t>(source),
                .committedTransactions = readNum<uint64_t>(source),
                .committedCommands = readNum<uint64_t>(source),
                .committedPathOperations = readNum<uint64_t>(source),
                .committedBytes = readNum<uint64_t>(source),
                .maxTransactionPathOperations = readNum<uint64_t>(source),
                .maxTransactionBytes = readNum<uint64_t>(source),
                .maxPendingBytes = readNum<uint64_t>(source),
                .totalDurabilityLatencyMicroseconds = readNum<uint64_t>(source),
                .maxDurabilityLatencyMicroseconds = readNum<uint64_t>(source),
                .busyRetryCount = readNum<uint64_t>(source),
                .busyRetryDelayMilliseconds = readNum<uint64_t>(source),
                .barrierCount = readNum<uint64_t>(source),
                .maintenanceCount = readNum<uint64_t>(source),
            };
            auto fatal = readNum<uint8_t>(source);
            if (fatal > 1)
                throw Error("invalid registration broker boolean value");
            stats.fatal = fatal;
            return RegistrationBrokerResponse{stats};
        }
        }
        throw Error("unknown registration broker operation");
    }();
    requireExhausted(source);
    return response;
}

} // namespace nix
