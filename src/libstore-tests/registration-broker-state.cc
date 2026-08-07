#include <algorithm>
#include <atomic>
#include <barrier>
#include <chrono>
#include <future>
#include <fstream>
#include <mutex>
#include <semaphore>
#include <thread>

#if defined(__linux__) && defined(__GLIBC__)
#  include <malloc.h>
#  include <unistd.h>
#endif

#include <gtest/gtest.h>

#include "nix/store/build-result.hh"
#include "nix/store/registration-broker-state.hh"
#include "nix/store/store-api.hh"

namespace nix {

namespace {

using namespace std::chrono_literals;

StorePath path(std::string_view name, char hashCharacter = 'g')
{
    return StorePath{std::string(32, hashCharacter) + "-" + std::string(name)};
}

Signature signature(std::string keyName, size_t size = 64)
{
    return {.keyName = std::move(keyName), .sig = std::string(size, '\0')};
}

std::set<Signature> highCardinalitySignatures(size_t count, size_t signatureBytes)
{
    std::set<Signature> signatures;
    for (size_t n = 0; n < count; ++n) {
        auto suffix = std::to_string(n);
        signatures.insert(signature("k" + std::string(7 - suffix.size(), '0') + suffix, signatureBytes));
    }
    return signatures;
}

#if defined(__linux__) && defined(__GLIBC__)
std::optional<uint64_t> residentMemoryBytes()
{
    std::ifstream statm{"/proc/self/statm"};
    uint64_t virtualPages;
    uint64_t residentPages;
    if (!(statm >> virtualPages >> residentPages))
        return std::nullopt;
    auto pageSize = sysconf(_SC_PAGESIZE);
    if (pageSize <= 0)
        return std::nullopt;
    return residentPages * static_cast<uint64_t>(pageSize);
}
#endif

ValidPathInfo pathInfo(std::string_view name, char hashCharacter = 'g')
{
    return ValidPathInfo{path(name, hashCharacter), UnkeyedValidPathInfo{"/nix/store", Hash::dummy}};
}

class FakeAdmissionSource : public RegistrationBrokerAdmissionSource
{
    mutable std::mutex mutex;
    std::map<StorePath, ValidPathInfo> pathInfos;
    std::map<DrvOutput, UnkeyedRealisation> realisations;
    std::map<StorePath, PreparedDerivationOutputs> derivationOutputs;

public:
    std::function<void(const StorePath &)> beforeQueryPathInfo;
    std::function<PreparedDerivationOutputs(const ValidPathInfo &)> prepareDerivationOutputsHook;
    std::atomic<uint64_t> pathInfoQueries{0};

    void putPath(ValidPathInfo info)
    {
        std::lock_guard lock{mutex};
        pathInfos.insert_or_assign(info.path, std::move(info));
    }

    void putRealisation(DrvOutput id, UnkeyedRealisation realisation)
    {
        std::lock_guard lock{mutex};
        realisations.insert_or_assign(std::move(id), std::move(realisation));
    }

    void putDerivationOutputs(StorePath drvPath, PreparedDerivationOutputs outputs)
    {
        std::lock_guard lock{mutex};
        derivationOutputs.insert_or_assign(std::move(drvPath), std::move(outputs));
    }

    std::optional<ValidPathInfo> queryPathInfo(const StorePath & path) override
    {
        ++pathInfoQueries;
        if (beforeQueryPathInfo)
            beforeQueryPathInfo(path);
        std::lock_guard lock{mutex};
        auto i = pathInfos.find(path);
        return i == pathInfos.end() ? std::nullopt : std::optional{i->second};
    }

    bool isValidPath(const StorePath & path) override
    {
        std::lock_guard lock{mutex};
        return pathInfos.contains(path);
    }

    std::optional<UnkeyedRealisation> queryRealisation(const DrvOutput & id) override
    {
        std::lock_guard lock{mutex};
        auto i = realisations.find(id);
        return i == realisations.end() ? std::nullopt : std::optional{i->second};
    }

    PreparedDerivationOutputs prepareDerivationOutputs(const ValidPathInfo & info) override
    {
        if (prepareDerivationOutputsHook)
            return prepareDerivationOutputsHook(info);
        std::lock_guard lock{mutex};
        auto i = derivationOutputs.find(info.path);
        return i == derivationOutputs.end() ? PreparedDerivationOutputs{} : i->second;
    }
};

void commitPathBatch(FakeAdmissionSource & source, const FlushBatch & batch)
{
    for (const auto & command : batch.commands)
        if (auto group = std::get_if<PreparedPathRegistrationGroup>(&command))
            for (const auto & registration : group->paths)
                source.putPath(registration.info);
}

uint64_t encodedPreparedCommandBytes(const StoreDirConfig & store, const PreparedRegistrationCommand & command)
{
    return std::visit(
        [&](const auto & value) {
            using T = std::decay_t<decltype(value)>;
            auto frame = [&] {
                if constexpr (std::is_same_v<T, PreparedPathRegistrationGroup>)
                    return makeRegistrationBrokerRequest(
                        store, 1, RegistrationBrokerAcceptPathRegistrationGroup{value});
                else if constexpr (std::is_same_v<T, PreparedRealisationBatch>)
                    return makeRegistrationBrokerRequest(store, 1, RegistrationBrokerAcceptRealisationBatch{value});
                else
                    return makeRegistrationBrokerRequest(store, 1, RegistrationBrokerAddSignatures{value});
            }();
            return frame.payload.size() + 3 * sizeof(uint64_t);
        },
        command);
}

} // namespace

TEST(RegistrationBrokerState, assigns_one_global_strictly_increasing_sequence)
{
    FakeAdmissionSource source;
    RegistrationBrokerState state{41};
    auto output = pathInfo("output");

    auto first = state.acceptPathRegistrationGroup({{output.path, output}}, source);
    auto second = state.acceptRealisationBatch(
        {Realisation{UnkeyedRealisation{.outPath = output.path}, DrvOutput{path("producer.drv"), "out"}}}, source);
    auto third = state.addSignatures(output.path, {signature("added")}, source);

    EXPECT_EQ(first, 1);
    EXPECT_EQ(second, 2);
    EXPECT_EQ(third, 3);
    EXPECT_EQ(state.getStats().lastAcceptedSequence, 3);
}

TEST(RegistrationBrokerState, serialized_command_bytes_match_real_encoder_for_every_mutation_variant)
{
    FakeAdmissionSource source;
    auto durable = pathInfo("encoded-durable");
    auto output = pathInfo("encoded-output");
    source.putPath(durable);
    source.putPath(output);
    auto inserted = pathInfo("encoded-inserted");
    Realisation realisation{
        UnkeyedRealisation{.outPath = output.path, .signatures = {signature("realisation-encoded", 73)}},
        DrvOutput{path("encoded-producer.drv"), "out"},
    };
    RegistrationBrokerState state{81};
    state.acceptPathRegistrationGroup({{inserted.path, inserted}}, source);
    state.acceptRealisationBatch({realisation}, source);
    state.addSignatures(durable.path, {signature("signature-encoded", 91)}, source);

    auto batch = state.selectFlushBatch(true);
    ASSERT_EQ(batch.commands.size(), 3);
    ASSERT_TRUE(std::holds_alternative<PreparedPathRegistrationGroup>(batch.commands[0]));
    ASSERT_TRUE(std::holds_alternative<PreparedRealisationBatch>(batch.commands[1]));
    ASSERT_TRUE(std::holds_alternative<AddSignaturesCommand>(batch.commands[2]));
    StoreDirConfig store{"/nix/store"};
    uint64_t exactBytes = 0;
    for (const auto & command : batch.commands)
        exactBytes += encodedPreparedCommandBytes(store, command);
    EXPECT_EQ(batch.serializedBytes, exactBytes);

    state.completeFlush(batch.through);
    auto stats = state.getStats();
    EXPECT_EQ(stats.committedBytes, exactBytes);
    EXPECT_EQ(stats.maxTransactionBytes, exactBytes);
}

TEST(RegistrationBrokerState, exact_byte_soft_limit_keeps_a_multi_path_group_whole)
{
    FakeAdmissionSource source;
    auto durable = pathInfo("boundary-durable");
    auto output = pathInfo("boundary-output");
    source.putPath(durable);
    source.putPath(output);
    auto firstPath = pathInfo("boundary-first");
    auto secondPath = pathInfo("boundary-second");
    ValidPathInfos group{{firstPath.path, firstPath}, {secondPath.path, secondPath}};
    Realisation realisation{
        UnkeyedRealisation{.outPath = output.path, .signatures = {signature("boundary-realisation", 37)}},
        DrvOutput{path("boundary-producer.drv"), "out"},
    };
    auto addedSignatures = std::set{signature("boundary-signature", 53)};

    RegistrationBrokerState probe{82};
    probe.acceptPathRegistrationGroup(group, source);
    probe.acceptRealisationBatch({realisation}, source);
    probe.addSignatures(durable.path, addedSignatures, source);
    auto probeBatch = probe.selectFlushBatch(true);
    ASSERT_EQ(probeBatch.commands.size(), 3);
    StoreDirConfig store{"/nix/store"};
    std::vector<uint64_t> exactBytes;
    for (const auto & command : probeBatch.commands)
        exactBytes.push_back(encodedPreparedCommandBytes(store, command));

    RegistrationBrokerLimits limits;
    limits.transactionBytes = exactBytes[0] + exactBytes[1];
    RegistrationBrokerState bounded{83, limits};
    bounded.acceptPathRegistrationGroup(group, source);
    bounded.acceptRealisationBatch({realisation}, source);
    bounded.addSignatures(durable.path, addedSignatures, source);

    auto firstBatch = bounded.selectFlushBatch(true);
    ASSERT_EQ(firstBatch.commands.size(), 2);
    EXPECT_EQ(firstBatch.pathCount, 3);
    EXPECT_EQ(firstBatch.serializedBytes, limits.transactionBytes);
    EXPECT_EQ(firstBatch.through, 2);
    bounded.completeFlush(firstBatch.through);

    auto secondBatch = bounded.selectFlushBatch(true);
    ASSERT_EQ(secondBatch.commands.size(), 1);
    EXPECT_EQ(secondBatch.serializedBytes, exactBytes[2]);
    EXPECT_EQ(secondBatch.through, 3);
    bounded.completeFlush(secondBatch.through);

    auto stats = bounded.getStats();
    auto exactTotal = exactBytes[0] + exactBytes[1] + exactBytes[2];
    EXPECT_EQ(stats.committedTransactions, 2);
    EXPECT_EQ(stats.committedBytes, exactTotal);
    EXPECT_EQ(stats.maxTransactionBytes, std::max(limits.transactionBytes, exactBytes[2]));
}

TEST(RegistrationBrokerState, publishes_every_pending_query_index_atomically)
{
    FakeAdmissionSource source;
    RegistrationBrokerState state{73};
    auto staged = pathInfo("staged");
    staged.sigs = {signature("path")};
    auto drv = pathInfo("consumer.drv");
    drv.references = {staged.path};
    auto output = path("consumer-output");
    source.putPath(pathInfo("consumer-output"));
    source.putDerivationOutputs(drv.path, {{"out", output}});
    auto sameHashLater = pathInfo("z-later", 'h');
    auto sameHashEarlier = pathInfo("a-earlier", 'h');

    auto sequence = state.acceptPathRegistrationGroup(
        {
            {staged.path, staged},
            {drv.path, drv},
            {sameHashLater.path, sameHashLater},
            {sameHashEarlier.path, sameHashEarlier},
        },
        source);

    ASSERT_TRUE(state.queryPendingPathInfo(staged.path));
    EXPECT_EQ(state.queryPendingPathInfo(staged.path)->sigs, staged.sigs);
    EXPECT_TRUE(state.queryPendingValidity(staged.path));
    EXPECT_FALSE(state.queryPendingValidity(path("absent")));

    auto paths = state.snapshotPendingPaths();
    EXPECT_EQ(paths.epoch, 73);
    EXPECT_EQ(paths.snapshotSequence, sequence);
    EXPECT_EQ(paths.paths, (StorePathSet{staged.path, drv.path, sameHashEarlier.path, sameHashLater.path}));

    auto referrers = state.snapshotPendingReferrers(staged.path);
    EXPECT_EQ(referrers.paths, (StorePathSet{drv.path}));
    EXPECT_EQ(referrers.snapshotSequence, sequence);

    auto derivers = state.queryPendingValidDerivers(output);
    EXPECT_EQ(derivers.paths, (StorePathSet{drv.path}));
    EXPECT_EQ(derivers.snapshotSequence, sequence);

    auto outputs = state.queryPendingDerivationOutputs(drv.path);
    ASSERT_TRUE(outputs.outputs);
    EXPECT_EQ(*outputs.outputs, (PreparedDerivationOutputs{{"out", output}}));
    EXPECT_EQ(outputs.snapshotSequence, sequence);

    EXPECT_EQ(state.queryPendingHashPart(sameHashLater.path.hashPart()), sameHashEarlier.path);
    EXPECT_FALSE(state.queryPendingHashPart(path("absent", 'j').hashPart()));

    DrvOutput id{drv.path, "out"};
    auto realisationSequence = state.acceptRealisationBatch(
        {Realisation{UnkeyedRealisation{.outPath = output, .signatures = {signature("realisation")}}, id}}, source);
    auto realisation = state.queryPendingRealisation(id);
    ASSERT_TRUE(realisation);
    EXPECT_EQ(realisation->outPath, output);
    EXPECT_EQ(realisation->signatures, (std::set{signature("realisation")}));
    EXPECT_EQ(state.getStats().lastAcceptedSequence, realisationSequence);
}

TEST(RegistrationBrokerState, keeps_later_update_indexed_while_selected_prefix_commits)
{
    FakeAdmissionSource source;
    RegistrationBrokerLimits limits;
    limits.transactionPaths = 1;
    RegistrationBrokerState state{1, limits};
    auto firstReference = pathInfo("first-reference");
    auto secondReference = pathInfo("second-reference");
    source.putPath(firstReference);
    source.putPath(secondReference);

    auto initial = pathInfo("value");
    initial.references = {firstReference.path};
    auto first = state.acceptPathRegistrationGroup({{initial.path, initial}}, source);
    auto selected = state.selectFlushBatch(true);
    ASSERT_EQ(selected.through, first);

    auto update = pathInfo("value");
    update.references = {secondReference.path};
    update.narSize = 99;
    auto second = state.acceptPathRegistrationGroup({{update.path, update}}, source);

    auto beforeCommit = state.queryPendingPathInfo(update.path);
    ASSERT_TRUE(beforeCommit);
    EXPECT_EQ(beforeCommit->references, (StorePathSet{firstReference.path, secondReference.path}));
    EXPECT_EQ(beforeCommit->narSize, 99);

    state.completeFlush(first);

    auto afterPrefixCommit = state.queryPendingPathInfo(update.path);
    ASSERT_TRUE(afterPrefixCommit);
    EXPECT_EQ(afterPrefixCommit->references, (StorePathSet{firstReference.path, secondReference.path}));
    EXPECT_EQ(state.getStats().pendingCommands, 1);

    auto remainder = state.selectFlushBatch(true);
    EXPECT_EQ(remainder.through, second);
    state.completeFlush(second);
    EXPECT_FALSE(state.queryPendingPathInfo(update.path));
}

TEST(RegistrationBrokerState, evicts_only_committed_contributions_from_every_index)
{
    FakeAdmissionSource source;
    RegistrationBrokerLimits limits;
    limits.transactionPaths = 1;
    RegistrationBrokerState state{1, limits};
    auto input = pathInfo("input");
    auto output = pathInfo("output");
    source.putPath(input);
    source.putPath(output);
    auto drv = pathInfo("consumer.drv");
    drv.references = {input.path};
    source.putDerivationOutputs(drv.path, {{"out", output.path}});

    auto insert = state.acceptPathRegistrationGroup({{drv.path, drv}}, source);
    auto insertBatch = state.selectFlushBatch(true);
    auto signatureUpdate = state.addSignatures(drv.path, {signature("later")}, source);
    state.completeFlush(insertBatch.through);

    ASSERT_TRUE(state.queryPendingPathInfo(drv.path));
    EXPECT_EQ(state.queryPendingPathInfo(drv.path)->sigs, (std::set{signature("later")}));
    EXPECT_EQ(state.snapshotPendingReferrers(input.path).paths, (StorePathSet{drv.path}));
    EXPECT_EQ(state.queryPendingValidDerivers(output.path).paths, (StorePathSet{drv.path}));
    ASSERT_TRUE(state.queryPendingDerivationOutputs(drv.path).outputs);
    EXPECT_EQ(
        *state.queryPendingDerivationOutputs(drv.path).outputs, (PreparedDerivationOutputs{{"out", output.path}}));
    EXPECT_EQ(state.queryPendingHashPart(drv.path.hashPart()), drv.path);

    auto signatureBatch = state.selectFlushBatch(true);
    EXPECT_EQ(signatureBatch.through, signatureUpdate);
    state.completeFlush(signatureBatch.through);
    EXPECT_FALSE(state.queryPendingPathInfo(drv.path));
    EXPECT_FALSE(state.queryPendingDerivationOutputs(drv.path).outputs);

    DrvOutput id{drv.path, "out"};
    auto firstRealisation = state.acceptRealisationBatch(
        {Realisation{UnkeyedRealisation{.outPath = output.path, .signatures = {signature("first")}}, id}}, source);
    auto firstRealisationBatch = state.selectFlushBatch(true);
    auto secondRealisation = state.acceptRealisationBatch(
        {Realisation{UnkeyedRealisation{.outPath = output.path, .signatures = {signature("second")}}, id}}, source);
    state.completeFlush(firstRealisationBatch.through);

    auto remaining = state.queryPendingRealisation(id);
    ASSERT_TRUE(remaining);
    EXPECT_EQ(remaining->signatures, (std::set{signature("first"), signature("second")}));
    EXPECT_EQ(firstRealisationBatch.through, firstRealisation);
    auto finalBatch = state.selectFlushBatch(true);
    EXPECT_EQ(finalBatch.through, secondRealisation);
    state.completeFlush(finalBatch.through);
    EXPECT_FALSE(state.queryPendingRealisation(id));
    EXPECT_EQ(state.getStats().lastFlushedSequence, secondRealisation);
    EXPECT_EQ(insert, 1);
}

TEST(RegistrationBrokerState, commit_then_eviction_has_no_path_info_gap)
{
    FakeAdmissionSource source;
    RegistrationBrokerState state{1};
    auto info = pathInfo("value");
    auto sequence = state.acceptPathRegistrationGroup({{info.path, info}}, source);
    auto batch = state.selectFlushBatch(true);

    ASSERT_TRUE(state.queryPendingPathInfo(info.path));
    commitPathBatch(source, batch);
    ASSERT_TRUE(state.queryPendingPathInfo(info.path));
    state.completeFlush(sequence);
    EXPECT_FALSE(state.queryPendingPathInfo(info.path));
    EXPECT_TRUE(source.queryPathInfo(info.path));
}

TEST(RegistrationBrokerState, accepts_durable_pending_and_any_acyclic_same_group_references)
{
    FakeAdmissionSource source;
    RegistrationBrokerState state{1};
    auto durable = pathInfo("durable");
    source.putPath(durable);
    auto pending = pathInfo("pending");
    state.acceptPathRegistrationGroup({{pending.path, pending}}, source);

    auto first = pathInfo("first");
    auto second = pathInfo("second");
    first.references = {second.path, durable.path, pending.path};

    EXPECT_NO_THROW(state.acceptPathRegistrationGroup({{first.path, first}, {second.path, second}}, source));

    auto missing = pathInfo("missing-user");
    missing.references = {path("not-registered")};
    auto before = state.getStats().lastAcceptedSequence;
    EXPECT_THROW(state.acceptPathRegistrationGroup({{missing.path, missing}}, source), InvalidPath);
    EXPECT_EQ(state.getStats().lastAcceptedSequence, before);

    auto cycleA = pathInfo("cycle-a");
    auto cycleB = pathInfo("cycle-b");
    cycleA.references = {cycleB.path};
    cycleB.references = {cycleA.path};
    EXPECT_THROW(state.acceptPathRegistrationGroup({{cycleA.path, cycleA}, {cycleB.path, cycleB}}, source), BuildError);
    EXPECT_EQ(state.getStats().lastAcceptedSequence, before);
}

TEST(RegistrationBrokerState, rejects_false_ca_assertions_only_while_the_path_is_still_new)
{
    FakeAdmissionSource source;
    RegistrationBrokerState state{1};

    for (auto method : {
             ContentAddressMethod::Raw::Text,
             ContentAddressMethod::Raw::Flat,
             ContentAddressMethod::Raw::NixArchive,
         }) {
        auto valid = pathInfo("valid-content-address-" + std::to_string(static_cast<unsigned int>(method)));
        valid.ca = ContentAddress{
            .method = method,
            .hash = hashString(HashAlgorithm::SHA256, "content"),
        };
        StoreDirConfig store{valid.storeDir};
        valid.path = store.makeFixedOutputPathFromCA(valid.path.name(), *valid.contentAddressWithReferences());
        EXPECT_NO_THROW(state.acceptPathRegistrationGroup({{valid.path, valid}}, source));
    }

    auto claimed = pathInfo("claimed-content-address");
    claimed.ca = ContentAddress{
        .method = ContentAddressMethod::Raw::Text,
        .hash = hashString(HashAlgorithm::SHA256, "not-the-path-hash"),
    };

    EXPECT_THROW(state.acceptPathRegistrationGroup({{claimed.path, claimed}}, source), Error);
    EXPECT_EQ(state.getStats().lastAcceptedSequence, 3);

    auto durable = claimed;
    durable.ca.reset();
    source.putPath(durable);
    EXPECT_NO_THROW(state.acceptPathRegistrationGroup({{claimed.path, claimed}}, source));
    EXPECT_EQ(state.getStats().lastAcceptedSequence, 4);
}

TEST(RegistrationBrokerState, discards_new_derivation_errors_if_a_concurrent_admission_makes_it_an_update)
{
    FakeAdmissionSource delayedSource;
    FakeAdmissionSource winningSource;
    RegistrationBrokerState state{1};
    auto drv = pathInfo("concurrent.drv");
    std::binary_semaphore preparationStarted{0};
    std::binary_semaphore releasePreparation{0};
    delayedSource.prepareDerivationOutputsHook = [&](const ValidPathInfo &) -> PreparedDerivationOutputs {
        preparationStarted.release();
        releasePreparation.acquire();
        throw Error("invalid new derivation");
    };

    auto delayedAdmission = std::async(
        std::launch::async, [&] { return state.acceptPathRegistrationGroup({{drv.path, drv}}, delayedSource); });
    preparationStarted.acquire();
    EXPECT_EQ(state.acceptPathRegistrationGroup({{drv.path, drv}}, winningSource), 1);
    releasePreparation.release();

    EXPECT_EQ(delayedAdmission.get(), 2);
    EXPECT_EQ(state.getStats().pendingCommands, 2);
}

TEST(RegistrationBrokerState, discards_new_ca_errors_if_a_concurrent_admission_makes_it_an_update)
{
    FakeAdmissionSource delayedSource;
    FakeAdmissionSource winningSource;
    RegistrationBrokerState state{1};
    auto incoming = pathInfo("concurrent-ca");
    auto reference = pathInfo("ca-reference");
    delayedSource.putPath(reference);
    incoming.references = {reference.path};
    incoming.ca = ContentAddress{
        .method = ContentAddressMethod::Raw::Flat,
        .hash = hashString(HashAlgorithm::SHA256, "content"),
    };

    std::binary_semaphore durableReadStarted{0};
    std::binary_semaphore releaseDurableRead{0};
    delayedSource.beforeQueryPathInfo = [&](const StorePath & queried) {
        if (queried == incoming.path) {
            durableReadStarted.release();
            releaseDurableRead.acquire();
        }
    };

    auto delayedAdmission = std::async(std::launch::async, [&] {
        return state.acceptPathRegistrationGroup({{incoming.path, incoming}}, delayedSource);
    });
    durableReadStarted.acquire();
    auto winner = incoming;
    winner.references.clear();
    winner.ca.reset();
    EXPECT_EQ(state.acceptPathRegistrationGroup({{winner.path, winner}}, winningSource), 1);
    releaseDurableRead.release();

    EXPECT_EQ(delayedAdmission.get(), 2);
    EXPECT_EQ(state.getStats().pendingCommands, 2);
}

TEST(RegistrationBrokerState, merges_compatible_realisations_and_rejects_invalid_or_incompatible_outputs)
{
    FakeAdmissionSource source;
    RegistrationBrokerState state{1};
    auto output = pathInfo("output");
    source.putPath(output);
    DrvOutput id{path("producer.drv"), "out"};
    source.putRealisation(id, UnkeyedRealisation{.outPath = output.path, .signatures = {signature("durable")}});

    state.acceptRealisationBatch(
        {Realisation{UnkeyedRealisation{.outPath = output.path, .signatures = {signature("first")}}, id}}, source);
    state.acceptRealisationBatch(
        {Realisation{UnkeyedRealisation{.outPath = output.path, .signatures = {signature("second")}}, id}}, source);

    auto effective = state.queryPendingRealisation(id);
    ASSERT_TRUE(effective);
    EXPECT_EQ(effective->signatures, (std::set{signature("durable"), signature("first"), signature("second")}));

    auto otherOutput = pathInfo("other-output");
    source.putPath(otherOutput);
    EXPECT_THROW(
        state.acceptRealisationBatch({Realisation{UnkeyedRealisation{.outPath = otherOutput.path}, id}}, source),
        Error);

    EXPECT_THROW(
        state.acceptRealisationBatch(
            {Realisation{UnkeyedRealisation{.outPath = path("invalid-output")}, DrvOutput{path("other.drv"), "out"}}},
            source),
        InvalidPath);
}

TEST(RegistrationBrokerState, signature_additions_follow_sequential_local_store_semantics)
{
    FakeAdmissionSource source;
    RegistrationBrokerState state{1};
    auto durable = pathInfo("durable");
    durable.sigs = {signature("durable")};
    source.putPath(durable);

    state.addSignatures(durable.path, {signature("first")}, source);
    state.addSignatures(durable.path, {signature("second")}, source);
    EXPECT_EQ(
        state.queryPendingPathInfo(durable.path)->sigs,
        (std::set{signature("durable"), signature("first"), signature("second")}));

    auto replacement = durable;
    replacement.sigs = {signature("replacement")};
    state.acceptPathRegistrationGroup({{replacement.path, replacement}}, source);
    EXPECT_EQ(state.queryPendingPathInfo(durable.path)->sigs, replacement.sigs);

    state.addSignatures(durable.path, {signature("last")}, source);
    EXPECT_EQ(state.queryPendingPathInfo(durable.path)->sigs, (std::set{signature("last"), signature("replacement")}));
}

TEST(RegistrationBrokerState, retries_durable_observations_when_commit_watermark_changes)
{
    FakeAdmissionSource source;
    RegistrationBrokerState state{1};
    auto committed = pathInfo("committed");
    auto first = state.acceptPathRegistrationGroup({{committed.path, committed}}, source);
    auto batch = state.selectFlushBatch(true);
    source.pathInfoQueries = 0;

    std::binary_semaphore durableReadStarted{0};
    std::binary_semaphore releaseDurableRead{0};
    auto incoming = pathInfo("incoming");
    source.beforeQueryPathInfo = [&](const StorePath & queried) {
        if (queried == incoming.path && source.pathInfoQueries == 1) {
            durableReadStarted.release();
            releaseDurableRead.acquire();
        }
        // This state read would deadlock if durable IO ran under the state mutex.
        (void) state.getStats();
    };

    auto accepted = std::async(
        std::launch::async, [&] { return state.acceptPathRegistrationGroup({{incoming.path, incoming}}, source); });
    durableReadStarted.acquire();
    commitPathBatch(source, batch);
    state.completeFlush(first);
    releaseDurableRead.release();

    EXPECT_EQ(accepted.get(), 2);
    EXPECT_GE(source.pathInfoQueries.load(), 2);
}

TEST(RegistrationBrokerState, rejects_hard_command_and_frame_bounds_before_sequence_assignment)
{
    FakeAdmissionSource source;
    auto durable = pathInfo("durable");
    source.putPath(durable);

    RegistrationBrokerLimits smallLimits;
    smallLimits.maxPendingBytes = 128;
    RegistrationBrokerState smallState{1, smallLimits};
    EXPECT_THROW(smallState.addSignatures(durable.path, {signature("too-large", 200)}, source), Error);
    EXPECT_EQ(smallState.getStats().lastAcceptedSequence, 0);

    RegistrationBrokerState frameState{1};
    auto queriesBefore = source.pathInfoQueries.load();
    EXPECT_THROW(
        frameState.addSignatures(
            durable.path, {signature("frame", static_cast<size_t>(maxRegistrationBrokerFrameSize))}, source),
        Error);
    EXPECT_EQ(frameState.getStats().lastAcceptedSequence, 0);
    EXPECT_EQ(source.pathInfoQueries.load(), queriesBefore);

    RegistrationBrokerState certifiedState{1};
    EXPECT_THROW(
        certifiedState.addSignatures(durable.path, {signature("small")}, source, maxRegistrationBrokerFrameSize + 1),
        Error);
    EXPECT_EQ(certifiedState.getStats().lastAcceptedSequence, 0);
    EXPECT_EQ(
        certifiedState.addSignatures(durable.path, {signature("at-boundary")}, source, maxRegistrationBrokerFrameSize),
        1);
}

TEST(RegistrationBrokerState, fallback_frame_measurement_matches_real_encoder_for_high_cardinality_commands)
{
    FakeAdmissionSource source;
    auto durable = pathInfo("durable");
    source.putPath(durable);
    StoreDirConfig store{durable.storeDir};

    {
        ValidPathInfos infos{{durable.path, durable}};
        RegistrationBrokerRequest request{RegistrationBrokerAcceptPathRegistrationGroup{PreparedPathRegistrationGroup{
            .paths = {{
                .info = durable,
                .disposition = PathRegistrationDisposition::Insert,
            }},
        }}};
        auto frame = makeRegistrationBrokerRequest(store, 1, request);
        auto encodedBodyBytes = frame.payload.size() + 3 * sizeof(uint64_t);
        auto & group = std::get<RegistrationBrokerAcceptPathRegistrationGroup>(request).group;
        EXPECT_EQ(measureRegistrationBrokerPathRegistrationFrameBody(store, infos), encodedBodyBytes);
        EXPECT_EQ(measureRegistrationBrokerPathRegistrationFrameBody(store, group), encodedBodyBytes);
    }

    {
        RegistrationBrokerRequest request{RegistrationBrokerAddSignatures{AddSignaturesCommand{
            .path = durable.path,
            .signatures = highCardinalitySignatures(512, 98'283),
            .estimatedBytes = 0,
        }}};
        auto frame = makeRegistrationBrokerRequest(store, 1, request);
        auto encodedBodyBytes = frame.payload.size() + 3 * sizeof(uint64_t);
        EXPECT_GT(encodedBodyBytes, maxRegistrationBrokerFrameSize - 8'192);
        EXPECT_LE(encodedBodyBytes, maxRegistrationBrokerFrameSize);
        auto & command = std::get<RegistrationBrokerAddSignatures>(request).command;
        EXPECT_EQ(
            measureRegistrationBrokerAddSignaturesFrameBody(store, command.path, command.signatures), encodedBodyBytes);
        frame.payload.clear();
        frame.payload.shrink_to_fit();

        RegistrationBrokerState state{1};
        EXPECT_EQ(state.addSignatures(command.path, std::move(command.signatures), source), 1);
    }

    {
        RegistrationBrokerRequest request{RegistrationBrokerAddSignatures{AddSignaturesCommand{
            .path = durable.path,
            .signatures = highCardinalitySignatures(512, 98'295),
            .estimatedBytes = 0,
        }}};
        EXPECT_THROW(makeRegistrationBrokerRequest(store, 2, request), Error);

        RegistrationBrokerState state{1};
        auto & command = std::get<RegistrationBrokerAddSignatures>(request).command;
        EXPECT_EQ(
            measureRegistrationBrokerAddSignaturesFrameBody(store, command.path, command.signatures),
            maxRegistrationBrokerFrameSize + 1);
        EXPECT_THROW(state.addSignatures(command.path, std::move(command.signatures), source), Error);
        EXPECT_EQ(state.getStats().lastAcceptedSequence, 0);
    }
}

TEST(RegistrationBrokerState, fallback_frame_bound_includes_generated_realisation_prerequisites)
{
    FakeAdmissionSource source;
    auto output = pathInfo("pending-output");
    RegistrationBrokerState state{1};
    auto outputSequence = state.acceptPathRegistrationGroup({{output.path, output}}, source);
    StoreDirConfig store{output.storeDir};

    PreparedRealisationBatch batch;
    constexpr size_t realisationCount = 4'096;
    batch.realisations.reserve(realisationCount);
    auto drvPath = path("producer.drv");
    for (size_t n = 0; n < realisationCount; ++n) {
        auto suffix = std::to_string(n);
        std::set<Signature> signatures;
        if (n == 0)
            signatures.insert(signature("payload", 49'700'000));
        batch.realisations.push_back(
            Realisation{
                UnkeyedRealisation{
                    .outPath = output.path,
                    .signatures = std::move(signatures),
                },
                DrvOutput{drvPath, "o" + std::string(4 - suffix.size(), '0') + suffix},
            });
    }

    RegistrationBrokerRequest request{RegistrationBrokerAcceptRealisationBatch{std::move(batch)}};
    auto & prepared = std::get<RegistrationBrokerAcceptRealisationBatch>(request).batch;
    auto inputFrame = makeRegistrationBrokerRequest(store, 1, request);
    auto inputBodyBytes = inputFrame.payload.size() + 3 * sizeof(uint64_t);
    EXPECT_GT(inputBodyBytes, maxRegistrationBrokerFrameSize - (1ULL << 20));
    EXPECT_LE(inputBodyBytes, maxRegistrationBrokerFrameSize);
    EXPECT_EQ(measureRegistrationBrokerRealisationFrameBody(store, prepared.realisations), inputBodyBytes);
    inputFrame.payload.clear();
    inputFrame.payload.shrink_to_fit();

    for (const auto & realisation : prepared.realisations)
        prepared.pathPrerequisites.insert_or_assign(realisation.id, outputSequence);
    EXPECT_THROW(makeRegistrationBrokerRequest(store, 2, request), Error);
    EXPECT_EQ(measureRegistrationBrokerRealisationFrameBody(store, prepared), maxRegistrationBrokerFrameSize + 1);

    EXPECT_THROW(state.acceptRealisationBatch(prepared.realisations, source), Error);
    EXPECT_EQ(state.getStats().lastAcceptedSequence, outputSequence);

    RegistrationBrokerState certifiedState{1};
    auto certifiedOutputSequence = certifiedState.acceptPathRegistrationGroup({{output.path, output}}, source);
    EXPECT_THROW(
        certifiedState.acceptRealisationBatch(std::move(prepared.realisations), source, inputBodyBytes), Error);
    EXPECT_EQ(certifiedState.getStats().lastAcceptedSequence, certifiedOutputSequence);
}

TEST(RegistrationBrokerState, accumulated_payloads_fit_within_the_reported_pending_memory_bound)
{
#if !defined(__linux__) || !defined(__GLIBC__)
    GTEST_SKIP() << "resident-memory accounting requires procfs and glibc malloc trimming";
#else
    FakeAdmissionSource source;
    auto output = pathInfo("payload-output");
    source.putPath(output);
    RegistrationBrokerState state{1};
    malloc_trim(0);
    auto before = residentMemoryBytes();
    ASSERT_TRUE(before);

    constexpr size_t commandCount = 12;
    constexpr size_t signatureBytes = 4ULL << 20;
    for (size_t n = 0; n < commandCount; ++n) {
        auto id = DrvOutput{path("payload-producer-" + std::to_string(n) + ".drv"), "out"};
        state.acceptRealisationBatch(
            {Realisation{
                UnkeyedRealisation{
                    .outPath = output.path,
                    .signatures = {signature("payload-" + std::to_string(n), signatureBytes)},
                },
                id}},
            source);
    }

    auto after = residentMemoryBytes();
    ASSERT_TRUE(after);
    auto residentGrowth = *after > *before ? *after - *before : 0;
    constexpr uint64_t allocatorTolerance = 8ULL << 20;
    EXPECT_LE(residentGrowth, state.getStats().pendingBytes + allocatorTolerance);
#endif
}

TEST(RegistrationBrokerState, blocked_producer_resumes_only_below_three_quarters_and_queries_stay_live)
{
    FakeAdmissionSource source;
    auto durable = pathInfo("durable");
    source.putPath(durable);
    RegistrationBrokerLimits limits;
    limits.flushDelay = 1h;
    limits.flushBytes = 10'000;
    limits.transactionBytes = 200;
    limits.maxPendingBytes = 10'500;
    RegistrationBrokerState state{1, limits};

    for (size_t n = 0; n < 6; ++n)
        state.addSignatures(durable.path, {signature("k" + std::to_string(n), 120)}, source);
    ASSERT_GT(state.getStats().pendingBytes, 7'875);

    std::binary_semaphore producerFinished{0};
    std::exception_ptr producerError;
    std::jthread producer([&] {
        try {
            state.addSignatures(durable.path, {signature("blocked", 120)}, source);
        } catch (...) {
            producerError = std::current_exception();
        }
        producerFinished.release();
    });

    ASSERT_TRUE(state.waitForFlushRequest());
    EXPECT_EQ(state.blockedAdmissions(), 1);
    EXPECT_TRUE(state.queryPendingValidity(durable.path));

    auto first = state.selectFlushBatch(true);
    ASSERT_EQ(first.commands.size(), 1);
    state.completeFlush(first.through);
    EXPECT_GT(state.getStats().pendingBytes, 7'875);
    EXPECT_EQ(state.blockedAdmissions(), 1);
    EXPECT_FALSE(producerFinished.try_acquire());

    auto second = state.selectFlushBatch(true);
    ASSERT_EQ(second.commands.size(), 1);
    state.completeFlush(second.through);
    producerFinished.acquire();
    EXPECT_FALSE(producerError);
    EXPECT_EQ(state.blockedAdmissions(), 0);
}

TEST(RegistrationBrokerState, barrier_forces_a_flush_and_waits_for_its_target)
{
    FakeAdmissionSource source;
    RegistrationBrokerState state{1};
    auto info = pathInfo("value");
    auto sequence = state.acceptPathRegistrationGroup({{info.path, info}}, source);
    std::binary_semaphore barrierFinished{0};

    std::jthread waiter([&] {
        state.barrier(sequence);
        barrierFinished.release();
    });
    ASSERT_TRUE(state.waitForFlushRequest());
    EXPECT_FALSE(barrierFinished.try_acquire());
    auto batch = state.selectFlushBatch(true);
    state.completeFlush(batch.through);
    barrierFinished.acquire();
    EXPECT_NO_THROW(state.barrier(sequence));
}

TEST(RegistrationBrokerState, quiesce_and_fatal_failure_wake_all_waiters)
{
    FakeAdmissionSource source;
    RegistrationBrokerState quiescing{1};
    auto info = pathInfo("value");
    auto sequence = quiescing.acceptPathRegistrationGroup({{info.path, info}}, source);
    std::binary_semaphore barrierFinished{0};
    std::exception_ptr barrierError;
    std::jthread barrier([&] {
        try {
            quiescing.barrier(sequence);
        } catch (...) {
            barrierError = std::current_exception();
        }
        barrierFinished.release();
    });
    ASSERT_TRUE(quiescing.waitForFlushRequest());
    quiescing.quiesce();
    barrierFinished.acquire();
    EXPECT_TRUE(barrierError);
    EXPECT_THROW(quiescing.acceptPathRegistrationGroup({{info.path, info}}, source), Error);
    EXPECT_FALSE(quiescing.selectFlushBatch(true).empty());

    RegistrationBrokerState failed{1};
    auto failedSequence = failed.acceptPathRegistrationGroup({{info.path, info}}, source);
    std::binary_semaphore failedBarrierFinished{0};
    std::exception_ptr failedBarrierError;
    std::jthread failedBarrier([&] {
        try {
            failed.barrier(failedSequence);
        } catch (...) {
            failedBarrierError = std::current_exception();
        }
        failedBarrierFinished.release();
    });
    ASSERT_TRUE(failed.waitForFlushRequest());
    failed.fail(std::make_exception_ptr(Error("writer failed")));
    failedBarrierFinished.acquire();
    EXPECT_TRUE(failedBarrierError);
    EXPECT_THROW(failed.addSignatures(info.path, {}, source), Error);
}

TEST(RegistrationBrokerState, quiesce_and_drain_waits_for_durability_and_index_cleanup)
{
    FakeAdmissionSource source;
    RegistrationBrokerLimits limits;
    limits.flushDelay = std::chrono::hours{1};
    RegistrationBrokerState state{1, limits};
    auto info = pathInfo("drained-before-quiesce");
    auto sequence = state.acceptPathRegistrationGroup({{info.path, info}}, source);

    auto draining = std::async(std::launch::async, [&] { state.quiesceAndDrain(); });
    ASSERT_TRUE(state.waitForFlushRequest());
    auto batch = state.selectFlushBatch(false);
    ASSERT_EQ(batch.through, sequence);
    EXPECT_EQ(draining.wait_for(0s), std::future_status::timeout);

    commitPathBatch(source, batch);
    state.completeFlush(batch.through);
    EXPECT_NO_THROW(draining.get());
    EXPECT_EQ(state.getStats().lastFlushedSequence, sequence);
    EXPECT_EQ(state.getStats().pendingCommands, 0);
    EXPECT_TRUE(state.snapshotPendingPaths().paths.empty());
    EXPECT_THROW(state.acceptPathRegistrationGroup({{info.path, info}}, source), Error);
}

TEST(RegistrationBrokerState, fatal_waiter_is_notified_by_failure)
{
    RegistrationBrokerState state{1};
    auto waiter = std::async(std::launch::async, [&] { return state.waitForFatal(); });

    state.fail(std::make_exception_ptr(Error("writer failed")));

    EXPECT_TRUE(waiter.get());
}

TEST(RegistrationBrokerState, maintenance_drains_reservations_and_serialises_leases)
{
    FakeAdmissionSource source;
    RegistrationBrokerState state{1};
    auto incoming = pathInfo("incoming");
    std::binary_semaphore durableReadStarted{0};
    std::binary_semaphore releaseDurableRead{0};
    source.beforeQueryPathInfo = [&](const StorePath & queried) {
        if (queried == incoming.path) {
            durableReadStarted.release();
            releaseDurableRead.acquire();
        }
    };

    auto admission = std::async(
        std::launch::async, [&] { return state.acceptPathRegistrationGroup({{incoming.path, incoming}}, source); });
    durableReadStarted.acquire();
    auto firstLease = std::async(std::launch::async, [&] { return state.beginMaintenance(); });

    ASSERT_TRUE(state.waitForFlushRequest());
    EXPECT_TRUE(state.selectFlushBatch(true).empty());
    releaseDurableRead.release();
    EXPECT_EQ(admission.get(), 1);

    ASSERT_TRUE(state.waitForFlushRequest());
    auto batch = state.selectFlushBatch(true);
    state.completeFlush(batch.through);
    auto firstToken = firstLease.get();
    EXPECT_NE(firstToken, 0);
    EXPECT_EQ(state.getStats().pendingCommands, 0);

    auto excluded = pathInfo("excluded-until-maintenance-ends");
    std::binary_semaphore excludedAdmissionStarted{0};
    auto excludedAdmission = std::async(std::launch::async, [&] {
        excludedAdmissionStarted.release();
        return state.acceptPathRegistrationGroup({{excluded.path, excluded}}, source);
    });
    excludedAdmissionStarted.acquire();
    EXPECT_EQ(excludedAdmission.wait_for(0s), std::future_status::timeout);
    EXPECT_EQ(state.getStats().lastAcceptedSequence, 1);
    state.endMaintenance(firstToken);
    EXPECT_EQ(excludedAdmission.get(), 2);
    auto excludedBatch = state.selectFlushBatch(true);
    state.completeFlush(excludedBatch.through);

    auto serialToken = state.beginMaintenance();
    std::binary_semaphore secondLeaseStarted{0};
    auto secondLease = std::async(std::launch::async, [&] {
        secondLeaseStarted.release();
        return state.beginMaintenance();
    });
    secondLeaseStarted.acquire();
    EXPECT_EQ(secondLease.wait_for(0s), std::future_status::timeout);
    state.endMaintenance(serialToken);
    auto secondToken = secondLease.get();
    EXPECT_GT(secondToken, serialToken);
    state.endMaintenance(secondToken);
    EXPECT_THROW(state.endMaintenance(secondToken), Error);
}

TEST(RegistrationBrokerState, parallel_acceptance_and_flush_preserve_all_sequences)
{
    FakeAdmissionSource source;
    RegistrationBrokerLimits limits;
    limits.flushDelay = 0ms;
    limits.flushPaths = 8;
    limits.flushBytes = 1'000;
    limits.transactionPaths = 7;
    limits.transactionBytes = 1'000;
    limits.maxPendingBytes = 4'000;
    RegistrationBrokerState state{1, limits};
    std::mutex sequenceMutex;
    std::vector<BrokerSequence> sequences;

    std::jthread flusher([&](std::stop_token stopToken) {
        while (state.waitForFlushRequest(stopToken)) {
            auto batch = state.selectFlushBatch(false);
            if (!batch.empty())
                state.completeFlush(batch.through);
        }
    });

    std::vector<std::jthread> producers;
    for (size_t producer = 0; producer < 4; ++producer)
        producers.emplace_back([&, producer] {
            for (size_t item = 0; item < 40; ++item) {
                auto info = pathInfo("p" + std::to_string(producer) + "-" + std::to_string(item));
                auto sequence = state.acceptPathRegistrationGroup({{info.path, info}}, source);
                std::lock_guard lock{sequenceMutex};
                sequences.push_back(sequence);
            }
        });
    producers.clear();

    auto target = state.getStats().lastAcceptedSequence;
    state.barrier(target);
    flusher.request_stop();
    state.notifyFlushWaiters();

    std::ranges::sort(sequences);
    ASSERT_EQ(sequences.size(), 160);
    for (size_t n = 0; n < sequences.size(); ++n)
        EXPECT_EQ(sequences[n], n + 1);
    auto stats = state.getStats();
    EXPECT_EQ(stats.lastAcceptedSequence, 160);
    EXPECT_EQ(stats.lastFlushedSequence, 160);
    EXPECT_EQ(stats.pendingCommands, 0);
}

} // namespace nix
