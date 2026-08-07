#include "nix/store/registration-broker-state.hh"

#include <algorithm>
#include <condition_variable>
#include <ctime>
#include <deque>
#include <limits>
#include <map>
#include <mutex>

#include "nix/store/build-result.hh"
#include "nix/store/store-api.hh"

namespace nix {

namespace {

uint64_t addBytes(uint64_t left, uint64_t right)
{
    if (right > std::numeric_limits<uint64_t>::max() - left)
        return std::numeric_limits<uint64_t>::max();
    return left + right;
}

uint64_t multiplyBytes(uint64_t value, uint64_t factor)
{
    if (value != 0 && factor > std::numeric_limits<uint64_t>::max() / value)
        return std::numeric_limits<uint64_t>::max();
    return value * factor;
}

uint64_t estimateSignatures(const std::set<Signature> & signatures)
{
    uint64_t bytes = 0;
    for (const auto & signature : signatures) {
        bytes = addBytes(bytes, signature.keyName.size());
        bytes = addBytes(bytes, 1);
        auto encodedUnits = addBytes(signature.sig.size(), 2) / 3;
        bytes = addBytes(bytes, multiplyBytes(encodedUnits, 4));
    }
    return bytes;
}

uint64_t estimatePathRegistration(const ValidPathInfo & info, const PreparedDerivationOutputs & outputs)
{
    uint64_t bytes = info.path.to_string().size();
    bytes = addBytes(bytes, info.narHash.to_string(HashFormat::Base16, true).size());
    bytes = addBytes(bytes, 32);
    if (info.deriver)
        bytes = addBytes(bytes, info.deriver->to_string().size());
    bytes = addBytes(bytes, renderContentAddress(info.ca).size());
    for (const auto & reference : info.references)
        bytes = addBytes(bytes, reference.to_string().size());
    bytes = addBytes(bytes, estimateSignatures(info.sigs));
    for (const auto & [outputName, outputPath] : outputs) {
        bytes = addBytes(bytes, outputName.size());
        bytes = addBytes(bytes, outputPath.to_string().size());
    }
    return bytes;
}

uint64_t estimateRealisation(const Realisation & realisation)
{
    uint64_t bytes = realisation.id.to_string().size();
    bytes = addBytes(bytes, realisation.outPath.to_string().size());
    return addBytes(bytes, estimateSignatures(realisation.signatures));
}

uint64_t estimateSignatureCommand(const StorePath & path, const std::set<Signature> & signatures)
{
    return addBytes(path.to_string().size(), estimateSignatures(signatures));
}

uint64_t estimatePathIndex(const ValidPathInfo & info, const std::optional<PreparedDerivationOutputs> & outputs)
{
    uint64_t bytes = 64;
    bytes = addBytes(bytes, info.storeDir.size());
    bytes = addBytes(bytes, info.path.to_string().size());
    bytes = addBytes(bytes, estimatePathRegistration(info, outputs.value_or(PreparedDerivationOutputs{})));
    bytes = addBytes(bytes, estimateSignatures(info.sigs));
    bytes = addBytes(bytes, multiplyBytes(32, info.references.size()));
    if (outputs)
        bytes = addBytes(bytes, multiplyBytes(32, outputs->size()));
    return bytes;
}

uint64_t estimateRealisationIndex(const Realisation & realisation)
{
    return addBytes(64, estimateRealisation(realisation));
}

template<typename Index>
void eraseVersionedContributions(Index & index, BrokerSequence through)
{
    for (auto i = index.begin(); i != index.end();) {
        auto & contributions = i->second;
        contributions.erase(contributions.begin(), contributions.upper_bound(through));
        if (contributions.empty())
            i = index.erase(i);
        else
            ++i;
    }
}

template<typename Index>
void eraseSetContributions(Index & index, BrokerSequence through)
{
    for (auto outer = index.begin(); outer != index.end();) {
        for (auto inner = outer->second.begin(); inner != outer->second.end();) {
            auto & sequences = inner->second;
            sequences.erase(sequences.begin(), sequences.upper_bound(through));
            if (sequences.empty())
                inner = outer->second.erase(inner);
            else
                ++inner;
        }
        if (outer->second.empty())
            outer = index.erase(outer);
        else
            ++outer;
    }
}

template<typename Index>
void eraseVersionedContribution(Index & index, BrokerSequence sequence)
{
    for (auto i = index.begin(); i != index.end();) {
        i->second.erase(sequence);
        if (i->second.empty())
            i = index.erase(i);
        else
            ++i;
    }
}

template<typename Index>
void eraseSetContribution(Index & index, BrokerSequence sequence)
{
    for (auto outer = index.begin(); outer != index.end();) {
        for (auto inner = outer->second.begin(); inner != outer->second.end();) {
            inner->second.erase(sequence);
            if (inner->second.empty())
                inner = outer->second.erase(inner);
            else
                ++inner;
        }
        if (outer->second.empty())
            outer = index.erase(outer);
        else
            ++outer;
    }
}

} // namespace

struct RegistrationBrokerState::Impl
{
    struct PathEffect
    {
        ValidPathInfo info;
        std::optional<PreparedDerivationOutputs> staticOutputs;
    };

    struct QueueEntry
    {
        BrokerSequence sequence;
        PreparedRegistrationCommand command;
        std::map<StorePath, PathEffect> pathEffects;
        std::map<DrvOutput, Realisation> realisationEffects;
        uint64_t pathCount;
        uint64_t serializedBytes;
        uint64_t pendingCharge;
        std::chrono::steady_clock::time_point acceptedAt;
    };

    uint64_t epoch;
    RegistrationBrokerLimits limits;
    std::string storeDir;
    StoreDirConfig store;

    mutable std::mutex mutex;
    std::condition_variable_any changed;

    std::deque<QueueEntry> queue;
    std::map<StorePath, std::map<BrokerSequence, PathEffect>> paths;
    std::map<StorePath, std::map<StorePath, std::set<BrokerSequence>>> referrers;
    std::map<StorePath, std::map<StorePath, std::set<BrokerSequence>>> validDerivers;
    std::map<StorePath, std::map<BrokerSequence, PreparedDerivationOutputs>> derivationOutputs;
    std::map<std::string, std::map<StorePath, std::set<BrokerSequence>>> hashCandidates;
    std::map<DrvOutput, std::map<BrokerSequence, Realisation>> realisations;
    std::map<StorePath, std::map<BrokerSequence, std::set<Signature>>> signatureUnions;

    BrokerSequence lastAccepted = 0;
    BrokerSequence lastFlushed = 0;
    BrokerSequence selectedThrough = 0;
    BrokerSequence forcedThrough = 0;
    uint64_t pendingBytes = 0;
    uint64_t pendingPaths = 0;
    uint64_t acceptedCommands = 0;
    uint64_t acceptedPathOperations = 0;
    uint64_t committedTransactions = 0;
    uint64_t committedCommands = 0;
    uint64_t committedPathOperations = 0;
    uint64_t committedBytes = 0;
    uint64_t maxTransactionPathOperations = 0;
    uint64_t maxTransactionBytes = 0;
    uint64_t maxPendingBytes = 0;
    uint64_t totalDurabilityLatencyMicroseconds = 0;
    uint64_t maxDurabilityLatencyMicroseconds = 0;
    uint64_t busyRetryCount = 0;
    uint64_t busyRetryDelayMilliseconds = 0;
    uint64_t barrierCount = 0;
    uint64_t maintenanceCount = 0;
    uint64_t activeReservations = 0;
    uint64_t blockedAdmissionCount = 0;
    bool backpressure = false;
    bool quiescing = false;
    std::exception_ptr fatalError;

    uint64_t flushRequestGeneration = 0;
    uint64_t consumedFlushRequestGeneration = 0;

    uint64_t maintenanceWaiters = 0;
    bool maintenanceOwner = false;
    std::optional<uint64_t> maintenanceToken;
    uint64_t nextMaintenanceToken = 1;

    Impl(uint64_t epoch, RegistrationBrokerLimits limits, std::string storeDir)
        : epoch(epoch)
        , limits(limits)
        , storeDir(std::move(storeDir))
        , store{this->storeDir}
    {
        if (epoch == 0)
            throw Error("registration broker epoch must be non-zero");
        if (limits.maxPendingBytes == 0)
            throw Error("registration broker maximum pending bytes must be non-zero");
    }

    [[noreturn]] void rethrowFatal() const
    {
        std::rethrow_exception(fatalError);
    }

    void checkAdmissionState() const
    {
        if (fatalError)
            rethrowFatal();
        if (quiescing)
            throw Error("registration broker is quiescing");
    }

    void requestFlush()
    {
        ++flushRequestGeneration;
        changed.notify_all();
    }

    bool admissionsBlockedForMaintenance() const
    {
        return maintenanceOwner || maintenanceWaiters != 0;
    }

    void beginAdmission()
    {
        std::unique_lock lock{mutex};
        changed.wait(lock, [&] { return fatalError || quiescing || !admissionsBlockedForMaintenance(); });
        checkAdmissionState();
        ++activeReservations;
    }

    void finishAdmission()
    {
        std::lock_guard lock{mutex};
        if (activeReservations == 0)
            std::terminate();
        --activeReservations;
        changed.notify_all();
    }

    void finishAdmission(std::unique_lock<std::mutex> &)
    {
        if (activeReservations == 0)
            std::terminate();
        --activeReservations;
        changed.notify_all();
    }

    std::optional<PathEffect> latestPath(const StorePath & path) const
    {
        auto i = paths.find(path);
        if (i == paths.end())
            return std::nullopt;
        return i->second.rbegin()->second;
    }

    std::optional<Realisation> latestRealisation(const DrvOutput & id) const
    {
        auto i = realisations.find(id);
        if (i == realisations.end())
            return std::nullopt;
        return i->second.rbegin()->second;
    }

    BrokerSequence latestPathSequence(const StorePath & path) const
    {
        auto i = paths.find(path);
        return i == paths.end() ? 0 : i->second.rbegin()->first;
    }

    bool belowResumeWatermark() const
    {
        return pendingBytes < limits.maxPendingBytes - limits.maxPendingBytes / 4;
    }

    bool capacityAvailable(uint64_t bytes) const
    {
        return bytes <= limits.maxPendingBytes - std::min(pendingBytes, limits.maxPendingBytes);
    }

    bool reserveCapacityOrWait(std::unique_lock<std::mutex> & lock, uint64_t bytes)
    {
        if (!backpressure && capacityAvailable(bytes))
            return true;

        if (!backpressure) {
            backpressure = true;
            requestFlush();
        }

        ++blockedAdmissionCount;
        changed.notify_all();
        changed.wait(lock, [&] { return fatalError || quiescing || !backpressure; });
        --blockedAdmissionCount;
        changed.notify_all();
        checkAdmissionState();
        return false;
    }

    void checkFrameBound(uint64_t measuredBytes, std::optional<uint64_t> encodedFrameBytes) const
    {
        auto bytes = encodedFrameBytes.value_or(measuredBytes);
        if (bytes > maxRegistrationBrokerFrameSize)
            throw Error(
                "registration command is too large for the broker frame limit (%d bytes)",
                maxRegistrationBrokerFrameSize);
    }

    void checkPendingBound(uint64_t bytes) const
    {
        if (bytes > limits.maxPendingBytes)
            throw Error(
                "registration command is too large for the pending queue limit (%d bytes)", limits.maxPendingBytes);
    }

    BrokerSequence nextSequence() const
    {
        if (lastAccepted == std::numeric_limits<BrokerSequence>::max())
            throw Error("registration broker sequence space exhausted");
        return lastAccepted + 1;
    }

    void addPathContribution(BrokerSequence sequence, const PathEffect & effect)
    {
        const auto & path = effect.info.path;
        paths[path].emplace(sequence, effect);
        signatureUnions[path].emplace(sequence, effect.info.sigs);
        hashCandidates[std::string{path.hashPart()}][path].insert(sequence);
        for (const auto & reference : effect.info.references)
            referrers[reference][path].insert(sequence);
        if (effect.staticOutputs) {
            derivationOutputs[path].emplace(sequence, *effect.staticOutputs);
            for (const auto & [_, output] : *effect.staticOutputs)
                validDerivers[output][path].insert(sequence);
        }
    }

    void publish(QueueEntry entry)
    {
        auto sequence = entry.sequence;
        try {
            for (const auto & [_, effect] : entry.pathEffects)
                addPathContribution(sequence, effect);
            for (const auto & [id, effect] : entry.realisationEffects)
                realisations[id].emplace(sequence, effect);
            entry.pathEffects.clear();
            entry.realisationEffects.clear();
            queue.push_back(std::move(entry));
        } catch (...) {
            eraseVersionedContribution(paths, sequence);
            eraseSetContribution(referrers, sequence);
            eraseSetContribution(validDerivers, sequence);
            eraseVersionedContribution(derivationOutputs, sequence);
            eraseSetContribution(hashCandidates, sequence);
            eraseVersionedContribution(realisations, sequence);
            eraseVersionedContribution(signatureUnions, sequence);
            throw;
        }

        const auto & published = queue.back();
        lastAccepted = published.sequence;
        pendingBytes = addBytes(pendingBytes, published.pendingCharge);
        pendingPaths = addBytes(pendingPaths, published.pathCount);
        acceptedCommands = addBytes(acceptedCommands, 1);
        acceptedPathOperations = addBytes(acceptedPathOperations, published.pathCount);
        maxPendingBytes = std::max(maxPendingBytes, pendingBytes);

        if (pendingBytes >= limits.maxPendingBytes)
            backpressure = true;
        if (backpressure || maintenanceOwner || quiescing || forcedThrough > lastFlushed
            || pendingBytes >= limits.flushBytes || pendingPaths >= limits.flushPaths)
            requestFlush();
        else
            changed.notify_all();
    }

    bool flushReady(std::chrono::steady_clock::time_point now) const
    {
        if (queue.empty())
            return false;
        return backpressure || quiescing || maintenanceOwner || forcedThrough > lastFlushed
               || pendingBytes >= limits.flushBytes || pendingPaths >= limits.flushPaths
               || now - queue.front().acceptedAt >= limits.flushDelay;
    }
};

RegistrationBrokerState::RegistrationBrokerState(uint64_t epoch, RegistrationBrokerLimits limits)
    : RegistrationBrokerState(epoch, "/nix/store", limits)
{
}

RegistrationBrokerState::RegistrationBrokerState(uint64_t epoch, std::string storeDir, RegistrationBrokerLimits limits)
    : impl(std::make_unique<Impl>(epoch, limits, std::move(storeDir)))
{
}

RegistrationBrokerState::~RegistrationBrokerState() = default;

BrokerSequence
RegistrationBrokerState::acceptPathRegistrationGroup(ValidPathInfos infos, RegistrationBrokerAdmissionSource & source)
{
    return acceptPathRegistrationGroup(std::move(infos), source, std::nullopt);
}

BrokerSequence RegistrationBrokerState::acceptPathRegistrationGroup(
    ValidPathInfos infos, RegistrationBrokerAdmissionSource & source, std::optional<uint64_t> encodedFrameBytes)
{
    if (infos.empty())
        throw Error("cannot accept an empty path registration group");

    uint64_t rawBytes = 0;
    for (const auto & [key, info] : infos) {
        if (key != info.path)
            throw Error("path registration map key does not match its path information");
        if (info.narHash.algo != HashAlgorithm::SHA256)
            throw Error("cannot register path '%s' because its NAR hash is not SHA-256", info.path.to_string());
        rawBytes = addBytes(rawBytes, estimatePathRegistration(info, {}));
    }
    impl->checkFrameBound(
        encodedFrameBytes ? 0 : measureRegistrationBrokerPathRegistrationFrameBody(impl->store, infos),
        encodedFrameBytes);
    impl->checkPendingBound(rawBytes);

    impl->beginAdmission();
    bool reservation = true;
    auto finishReservation = [&] {
        if (reservation) {
            impl->finishAdmission();
            reservation = false;
        }
    };

    try {
        while (true) {
            auto acceptedAt = time(nullptr);
            BrokerSequence durableWatermark;
            std::map<StorePath, Impl::PathEffect> pendingBases;
            StorePathSet pendingPaths;
            {
                std::lock_guard lock{impl->mutex};
                impl->checkAdmissionState();
                durableWatermark = impl->lastFlushed;
                for (const auto & [path, _] : infos)
                    if (auto base = impl->latestPath(path))
                        pendingBases.emplace(path, std::move(*base));
                for (const auto & [path, _] : impl->paths)
                    pendingPaths.insert(path);
            }

            std::map<StorePath, std::optional<ValidPathInfo>> durableBases;
            for (const auto & [path, _] : infos)
                if (!pendingBases.contains(path))
                    durableBases.emplace(path, source.queryPathInfo(path));

            struct PreparedOutputsObservation
            {
                PreparedDerivationOutputs outputs;
                std::exception_ptr error;
            };

            struct ContentAddressObservation
            {
                bool matches = false;
                std::exception_ptr error;
            };

            std::map<StorePath, PreparedOutputsObservation> preparedOutputs;
            std::map<StorePath, ContentAddressObservation> insertionContentAddresses;
            StorePathSet durableReferences;
            StorePathSet groupPaths;
            for (const auto & [path, _] : infos)
                groupPaths.insert(path);

            for (const auto & [path, incoming] : infos) {
                std::optional<ValidPathInfo> base;
                if (auto i = pendingBases.find(path); i != pendingBases.end())
                    base = i->second.info;
                else if (auto i = durableBases.find(path); i != durableBases.end())
                    base = i->second;

                auto effective = mergePathRegistration(std::move(base), incoming, acceptedAt);
                if (effective.disposition == PathRegistrationDisposition::Insert) {
                    if (effective.info.ca) {
                        ContentAddressObservation observation;
                        auto validShape = effective.info.ca->method.raw != ContentAddressMethod::Raw::Text
                                          || (effective.info.ca->hash.algo == HashAlgorithm::SHA256
                                              && !effective.info.references.contains(effective.info.path));
                        if (validShape) {
                            try {
                                StoreDirConfig store{effective.info.storeDir};
                                observation.matches =
                                    store.makeFixedOutputPathFromCA(
                                        effective.info.path.name(), *effective.info.contentAddressWithReferences())
                                    == effective.info.path;
                            } catch (...) {
                                observation.error = std::current_exception();
                            }
                        }
                        insertionContentAddresses.emplace(path, std::move(observation));
                    }
                    if (path.isDerivation()) {
                        PreparedOutputsObservation observation;
                        try {
                            observation.outputs = source.prepareDerivationOutputs(effective.info);
                        } catch (...) {
                            observation.error = std::current_exception();
                        }
                        preparedOutputs.emplace(path, std::move(observation));
                    }
                }

                for (const auto & reference : effective.info.references) {
                    if (groupPaths.contains(reference) || pendingPaths.contains(reference))
                        continue;
                    if (source.isValidPath(reference))
                        durableReferences.insert(reference);
                }
            }

            std::unique_lock lock{impl->mutex};
            impl->checkAdmissionState();
            if (impl->lastFlushed != durableWatermark)
                continue;

            PreparedPathRegistrationGroup group;
            std::map<StorePath, Impl::PathEffect> effects;
            StorePathSet available = durableReferences;
            for (const auto & [path, _] : impl->paths)
                available.insert(path);
            for (const auto & [_, base] : durableBases)
                if (base) {
                    available.insert(base->path);
                    available.insert(base->references.begin(), base->references.end());
                }

            for (const auto & [path, incoming] : infos) {
                auto pendingBase = impl->latestPath(path);
                std::optional<ValidPathInfo> base;
                if (pendingBase) {
                    base = pendingBase->info;
                    available.insert(pendingBase->info.references.begin(), pendingBase->info.references.end());
                } else {
                    base = durableBases.at(path);
                }

                auto effective = mergePathRegistration(std::move(base), incoming, acceptedAt);
                if (effective.disposition == PathRegistrationDisposition::Insert && effective.info.ca) {
                    const auto & observation = insertionContentAddresses.at(path);
                    if (observation.error)
                        std::rethrow_exception(observation.error);
                    if (!observation.matches)
                        throw Error(
                            "cannot add path '%s' to the Nix store because it claims to be content-addressed but isn't",
                            effective.info.path.to_string());
                }
                std::optional<PreparedDerivationOutputs> effectiveOutputs;
                PreparedDerivationOutputs commandOutputs;
                if (effective.disposition == PathRegistrationDisposition::Insert && path.isDerivation()) {
                    auto & observation = preparedOutputs.at(path);
                    if (observation.error)
                        std::rethrow_exception(observation.error);
                    commandOutputs = observation.outputs;
                    effectiveOutputs = commandOutputs;
                } else if (pendingBase && pendingBase->staticOutputs) {
                    effectiveOutputs = pendingBase->staticOutputs;
                }

                group.estimatedBytes = addBytes(
                    group.estimatedBytes,
                    estimatePathRegistration(effective.info, effectiveOutputs.value_or(PreparedDerivationOutputs{})));
                effects.emplace(
                    path,
                    Impl::PathEffect{
                        .info = effective.info,
                        .staticOutputs = std::move(effectiveOutputs),
                    });
                group.paths.push_back(
                    PreparedPathRegistration{
                        .info = std::move(effective.info),
                        .disposition = effective.disposition,
                        .staticOutputs = std::move(commandOutputs),
                    });
            }

            validateRegistrationGraph(group, available);
            uint64_t pendingCharge = group.estimatedBytes;
            for (const auto & [_, effect] : effects)
                pendingCharge = addBytes(pendingCharge, estimatePathIndex(effect.info, effect.staticOutputs));
            auto preparationWatermark = impl->lastAccepted;
            lock.unlock();
            auto serializedBytes = measureRegistrationBrokerPathRegistrationFrameBody(impl->store, group);
            impl->checkFrameBound(serializedBytes, std::nullopt);
            impl->checkPendingBound(pendingCharge);
            lock.lock();
            impl->checkAdmissionState();
            if (impl->lastFlushed != durableWatermark || impl->lastAccepted != preparationWatermark)
                continue;
            if (!impl->reserveCapacityOrWait(lock, pendingCharge))
                continue;

            auto sequence = impl->nextSequence();
            PreparedRegistrationCommand command{std::move(group)};
            impl->publish(
                Impl::QueueEntry{
                    .sequence = sequence,
                    .command = std::move(command),
                    .pathEffects = std::move(effects),
                    .pathCount = infos.size(),
                    .serializedBytes = serializedBytes,
                    .pendingCharge = pendingCharge,
                    .acceptedAt = std::chrono::steady_clock::now(),
                });
            impl->finishAdmission(lock);
            reservation = false;
            return sequence;
        }
    } catch (...) {
        finishReservation();
        throw;
    }
}

BrokerSequence RegistrationBrokerState::acceptRealisationBatch(
    std::vector<Realisation> incomingRealisations, RegistrationBrokerAdmissionSource & source)
{
    return acceptRealisationBatch(std::move(incomingRealisations), source, std::nullopt);
}

BrokerSequence RegistrationBrokerState::acceptRealisationBatch(
    std::vector<Realisation> incomingRealisations,
    RegistrationBrokerAdmissionSource & source,
    std::optional<uint64_t> encodedFrameBytes)
{
    if (incomingRealisations.empty())
        throw Error("cannot accept an empty realisation batch");
    uint64_t rawBytes = 0;
    for (const auto & realisation : incomingRealisations)
        rawBytes = addBytes(rawBytes, estimateRealisation(realisation));
    impl->checkFrameBound(
        encodedFrameBytes ? 0 : measureRegistrationBrokerRealisationFrameBody(impl->store, incomingRealisations),
        encodedFrameBytes);
    impl->checkPendingBound(rawBytes);

    impl->beginAdmission();
    bool reservation = true;
    auto finishReservation = [&] {
        if (reservation) {
            impl->finishAdmission();
            reservation = false;
        }
    };

    try {
        while (true) {
            BrokerSequence durableWatermark;
            std::map<DrvOutput, Realisation> pendingBases;
            StorePathSet pendingPaths;
            {
                std::lock_guard lock{impl->mutex};
                impl->checkAdmissionState();
                durableWatermark = impl->lastFlushed;
                for (const auto & incoming : incomingRealisations)
                    if (auto base = impl->latestRealisation(incoming.id))
                        pendingBases.insert_or_assign(incoming.id, std::move(*base));
                for (const auto & [path, _] : impl->paths)
                    pendingPaths.insert(path);
            }

            std::map<DrvOutput, std::optional<UnkeyedRealisation>> durableBases;
            std::map<StorePath, bool> durableValidity;
            for (const auto & incoming : incomingRealisations) {
                if (!pendingBases.contains(incoming.id) && !durableBases.contains(incoming.id))
                    durableBases.emplace(incoming.id, source.queryRealisation(incoming.id));
                if (!pendingPaths.contains(incoming.outPath) && !durableValidity.contains(incoming.outPath))
                    durableValidity.emplace(incoming.outPath, source.isValidPath(incoming.outPath));
            }

            std::unique_lock lock{impl->mutex};
            impl->checkAdmissionState();
            if (impl->lastFlushed != durableWatermark)
                continue;

            PreparedRealisationBatch batch;
            std::map<DrvOutput, Realisation> effects;
            for (const auto & incoming : incomingRealisations) {
                if (!impl->latestPath(incoming.outPath) && !durableValidity.at(incoming.outPath))
                    throw InvalidPath(
                        "cannot register realisation '%s' because output path '%s' is not valid",
                        incoming.id.to_string(),
                        incoming.outPath.to_string());

                std::optional<UnkeyedRealisation> base;
                if (auto i = effects.find(incoming.id); i != effects.end())
                    base = i->second;
                else if (auto pending = impl->latestRealisation(incoming.id))
                    base = *pending;
                else
                    base = durableBases.at(incoming.id);

                auto merged = mergeRealisation(std::move(base), incoming);
                Realisation effective{merged, incoming.id};
                batch.estimatedBytes = addBytes(batch.estimatedBytes, estimateRealisation(effective));
                if (auto prerequisite = impl->latestPathSequence(incoming.outPath))
                    batch.pathPrerequisites.insert_or_assign(incoming.id, prerequisite);
                batch.realisations.push_back(effective);
                effects.insert_or_assign(incoming.id, std::move(effective));
            }

            uint64_t pendingCharge = batch.estimatedBytes;
            for (const auto & [_, effect] : effects)
                pendingCharge = addBytes(pendingCharge, estimateRealisationIndex(effect));
            auto preparationWatermark = impl->lastAccepted;
            lock.unlock();
            auto serializedBytes = measureRegistrationBrokerRealisationFrameBody(impl->store, batch);
            impl->checkFrameBound(serializedBytes, std::nullopt);
            impl->checkPendingBound(pendingCharge);
            lock.lock();
            impl->checkAdmissionState();
            if (impl->lastFlushed != durableWatermark || impl->lastAccepted != preparationWatermark)
                continue;
            if (!impl->reserveCapacityOrWait(lock, pendingCharge))
                continue;

            auto sequence = impl->nextSequence();
            auto pathCount = batch.realisations.size();
            PreparedRegistrationCommand command{std::move(batch)};
            impl->publish(
                Impl::QueueEntry{
                    .sequence = sequence,
                    .command = std::move(command),
                    .realisationEffects = std::move(effects),
                    .pathCount = pathCount,
                    .serializedBytes = serializedBytes,
                    .pendingCharge = pendingCharge,
                    .acceptedAt = std::chrono::steady_clock::now(),
                });
            impl->finishAdmission(lock);
            reservation = false;
            return sequence;
        }
    } catch (...) {
        finishReservation();
        throw;
    }
}

BrokerSequence RegistrationBrokerState::addSignatures(
    StorePath path, std::set<Signature> signatures, RegistrationBrokerAdmissionSource & source)
{
    return addSignatures(std::move(path), std::move(signatures), source, std::nullopt);
}

BrokerSequence RegistrationBrokerState::addSignatures(
    StorePath path,
    std::set<Signature> signatures,
    RegistrationBrokerAdmissionSource & source,
    std::optional<uint64_t> encodedFrameBytes)
{
    auto estimatedBytes = estimateSignatureCommand(path, signatures);
    auto serializedBytes = measureRegistrationBrokerAddSignaturesFrameBody(impl->store, path, signatures);
    impl->checkFrameBound(serializedBytes, encodedFrameBytes);
    impl->checkPendingBound(estimatedBytes);
    impl->beginAdmission();
    bool reservation = true;
    auto finishReservation = [&] {
        if (reservation) {
            impl->finishAdmission();
            reservation = false;
        }
    };

    try {
        while (true) {
            BrokerSequence durableWatermark;
            std::optional<Impl::PathEffect> pendingBase;
            {
                std::lock_guard lock{impl->mutex};
                impl->checkAdmissionState();
                durableWatermark = impl->lastFlushed;
                pendingBase = impl->latestPath(path);
            }
            std::optional<ValidPathInfo> durableBase;
            if (!pendingBase)
                durableBase = source.queryPathInfo(path);

            std::unique_lock lock{impl->mutex};
            impl->checkAdmissionState();
            if (impl->lastFlushed != durableWatermark)
                continue;

            auto latest = impl->latestPath(path);
            ValidPathInfo effective = [&]() -> ValidPathInfo {
                if (latest)
                    return latest->info;
                if (durableBase)
                    return *durableBase;
                throw InvalidPath("path '%s' is not valid", path.to_string());
            }();
            effective.sigs = mergeSignatures(effective.sigs, signatures);

            auto pendingCharge =
                addBytes(estimatedBytes, estimatePathIndex(effective, latest ? latest->staticOutputs : std::nullopt));
            impl->checkPendingBound(pendingCharge);

            if (!impl->reserveCapacityOrWait(lock, pendingCharge))
                continue;

            auto sequence = impl->nextSequence();
            AddSignaturesCommand signatureCommand{
                .path = path,
                .signatures = std::move(signatures),
                .estimatedBytes = estimatedBytes,
            };
            PreparedRegistrationCommand command{std::move(signatureCommand)};
            std::map<StorePath, Impl::PathEffect> effects;
            effects.emplace(
                path,
                Impl::PathEffect{
                    .info = std::move(effective),
                    .staticOutputs = latest ? latest->staticOutputs : std::nullopt,
                });
            impl->publish(
                Impl::QueueEntry{
                    .sequence = sequence,
                    .command = std::move(command),
                    .pathEffects = std::move(effects),
                    .pathCount = 1,
                    .serializedBytes = serializedBytes,
                    .pendingCharge = pendingCharge,
                    .acceptedAt = std::chrono::steady_clock::now(),
                });
            impl->finishAdmission(lock);
            reservation = false;
            return sequence;
        }
    } catch (...) {
        finishReservation();
        throw;
    }
}

std::optional<ValidPathInfo> RegistrationBrokerState::queryPendingPathInfo(const StorePath & path) const
{
    std::lock_guard lock{impl->mutex};
    auto effect = impl->latestPath(path);
    return effect ? std::optional{effect->info} : std::nullopt;
}

bool RegistrationBrokerState::queryPendingValidity(const StorePath & path) const
{
    std::lock_guard lock{impl->mutex};
    return impl->paths.contains(path);
}

RegistrationBrokerPaths RegistrationBrokerState::snapshotPendingPaths() const
{
    std::lock_guard lock{impl->mutex};
    StorePathSet paths;
    for (const auto & [path, _] : impl->paths)
        paths.insert(path);
    return {.paths = std::move(paths), .epoch = impl->epoch, .snapshotSequence = impl->lastAccepted};
}

RegistrationBrokerPaths RegistrationBrokerState::snapshotPendingReferrers(const StorePath & path) const
{
    std::lock_guard lock{impl->mutex};
    StorePathSet paths;
    if (auto i = impl->referrers.find(path); i != impl->referrers.end())
        for (const auto & [referrer, _] : i->second)
            paths.insert(referrer);
    return {.paths = std::move(paths), .epoch = impl->epoch, .snapshotSequence = impl->lastAccepted};
}

RegistrationBrokerPaths RegistrationBrokerState::queryPendingValidDerivers(const StorePath & path) const
{
    std::lock_guard lock{impl->mutex};
    StorePathSet paths;
    if (auto i = impl->validDerivers.find(path); i != impl->validDerivers.end())
        for (const auto & [deriver, _] : i->second)
            paths.insert(deriver);
    return {.paths = std::move(paths), .epoch = impl->epoch, .snapshotSequence = impl->lastAccepted};
}

RegistrationBrokerDerivationOutputs RegistrationBrokerState::queryPendingDerivationOutputs(const StorePath & path) const
{
    std::lock_guard lock{impl->mutex};
    std::optional<PreparedDerivationOutputs> outputs;
    if (auto i = impl->derivationOutputs.find(path); i != impl->derivationOutputs.end())
        outputs = i->second.rbegin()->second;
    return {.outputs = std::move(outputs), .epoch = impl->epoch, .snapshotSequence = impl->lastAccepted};
}

std::optional<StorePath> RegistrationBrokerState::queryPendingHashPart(std::string_view hashPart) const
{
    std::lock_guard lock{impl->mutex};
    auto i = impl->hashCandidates.find(std::string{hashPart});
    if (i == impl->hashCandidates.end() || i->second.empty())
        return std::nullopt;
    return i->second.begin()->first;
}

std::optional<Realisation> RegistrationBrokerState::queryPendingRealisation(const DrvOutput & id) const
{
    std::lock_guard lock{impl->mutex};
    return impl->latestRealisation(id);
}

FlushBatch RegistrationBrokerState::selectFlushBatch(bool force)
{
    std::lock_guard lock{impl->mutex};
    if (impl->fatalError)
        impl->rethrowFatal();
    if (impl->selectedThrough != 0 || impl->queue.empty())
        return {};
    if (!force && !impl->flushReady(std::chrono::steady_clock::now()))
        return {};

    FlushBatch result;
    for (const auto & entry : impl->queue) {
        auto nextPaths = addBytes(result.pathCount, entry.pathCount);
        auto nextBytes = addBytes(result.serializedBytes, entry.serializedBytes);
        if (!result.empty() && (nextPaths > impl->limits.transactionPaths || nextBytes > impl->limits.transactionBytes))
            break;
        result.commands.push_back(entry.command);
        result.through = entry.sequence;
        result.pathCount = nextPaths;
        result.serializedBytes = nextBytes;
    }
    impl->selectedThrough = result.through;
    return result;
}

void RegistrationBrokerState::completeFlush(BrokerSequence through)
{
    completeFlush(through, std::chrono::steady_clock::now());
}

void RegistrationBrokerState::completeFlush(BrokerSequence through, std::chrono::steady_clock::time_point durableAt)
{
    std::lock_guard lock{impl->mutex};
    if (impl->fatalError)
        impl->rethrowFatal();
    if (through == 0 || through != impl->selectedThrough)
        throw Error("registration flush completion does not match the selected batch");

    uint64_t transactionCommands = 0;
    uint64_t transactionPaths = 0;
    uint64_t transactionBytes = 0;
    while (!impl->queue.empty() && impl->queue.front().sequence <= through) {
        const auto & entry = impl->queue.front();
        transactionCommands = addBytes(transactionCommands, 1);
        transactionPaths = addBytes(transactionPaths, entry.pathCount);
        transactionBytes = addBytes(transactionBytes, entry.serializedBytes);
        auto latency = std::max<int64_t>(
            1, std::chrono::duration_cast<std::chrono::microseconds>(durableAt - entry.acceptedAt).count());
        impl->totalDurabilityLatencyMicroseconds =
            addBytes(impl->totalDurabilityLatencyMicroseconds, static_cast<uint64_t>(latency));
        impl->maxDurabilityLatencyMicroseconds =
            std::max(impl->maxDurabilityLatencyMicroseconds, static_cast<uint64_t>(latency));
        impl->pendingBytes -= entry.pendingCharge;
        impl->pendingPaths -= entry.pathCount;
        impl->queue.pop_front();
    }
    impl->committedTransactions = addBytes(impl->committedTransactions, 1);
    impl->committedCommands = addBytes(impl->committedCommands, transactionCommands);
    impl->committedPathOperations = addBytes(impl->committedPathOperations, transactionPaths);
    impl->committedBytes = addBytes(impl->committedBytes, transactionBytes);
    impl->maxTransactionPathOperations = std::max(impl->maxTransactionPathOperations, transactionPaths);
    impl->maxTransactionBytes = std::max(impl->maxTransactionBytes, transactionBytes);
    eraseVersionedContributions(impl->paths, through);
    eraseSetContributions(impl->referrers, through);
    eraseSetContributions(impl->validDerivers, through);
    eraseVersionedContributions(impl->derivationOutputs, through);
    eraseSetContributions(impl->hashCandidates, through);
    eraseVersionedContributions(impl->realisations, through);
    eraseVersionedContributions(impl->signatureUnions, through);

    impl->lastFlushed = through;
    impl->selectedThrough = 0;
    if (impl->forcedThrough <= impl->lastFlushed)
        impl->forcedThrough = 0;
    if (impl->backpressure && impl->belowResumeWatermark())
        impl->backpressure = false;

    if (impl->flushReady(std::chrono::steady_clock::now()))
        impl->requestFlush();
    else
        impl->changed.notify_all();
}

void RegistrationBrokerState::recordBusyRetry()
{
    std::lock_guard lock{impl->mutex};
    impl->busyRetryCount = addBytes(impl->busyRetryCount, 1);
}

void RegistrationBrokerState::recordBusyRetryDelay(std::chrono::milliseconds elapsed)
{
    std::lock_guard lock{impl->mutex};
    impl->busyRetryDelayMilliseconds =
        addBytes(impl->busyRetryDelayMilliseconds, static_cast<uint64_t>(std::max<int64_t>(0, elapsed.count())));
}

bool RegistrationBrokerState::waitForFlushRequest(std::stop_token stopToken)
{
    std::unique_lock lock{impl->mutex};
    while (true) {
        if (stopToken.stop_requested() || impl->fatalError)
            return false;
        if (impl->flushRequestGeneration != impl->consumedFlushRequestGeneration) {
            impl->consumedFlushRequestGeneration = impl->flushRequestGeneration;
            return true;
        }
        auto now = std::chrono::steady_clock::now();
        if (impl->flushReady(now))
            return true;
        if (impl->queue.empty()) {
            if (!impl->changed.wait(lock, stopToken, [&] {
                    return impl->fatalError || !impl->queue.empty()
                           || impl->flushRequestGeneration != impl->consumedFlushRequestGeneration;
                }))
                return false;
        } else {
            auto deadline = impl->queue.front().acceptedAt + impl->limits.flushDelay;
            if (!impl->changed.wait_until(lock, stopToken, deadline, [&] {
                    return impl->fatalError || impl->flushRequestGeneration != impl->consumedFlushRequestGeneration
                           || impl->flushReady(std::chrono::steady_clock::now());
                })) {
                if (stopToken.stop_requested())
                    return false;
                return true;
            }
        }
    }
}

void RegistrationBrokerState::notifyFlushWaiters()
{
    impl->changed.notify_all();
}

void RegistrationBrokerState::fail(std::exception_ptr error)
{
    std::lock_guard lock{impl->mutex};
    impl->selectedThrough = 0;
    if (!impl->fatalError)
        impl->fatalError = error ? std::move(error) : std::make_exception_ptr(Error("registration broker failed"));
    impl->changed.notify_all();
}

void RegistrationBrokerState::abortFlusher(std::exception_ptr error)
{
    std::lock_guard lock{impl->mutex};
    if (!impl->queue.empty() || impl->selectedThrough != 0 || impl->activeReservations != 0) {
        impl->selectedThrough = 0;
        impl->forcedThrough = 0;
        if (!impl->fatalError)
            impl->fatalError =
                error ? std::move(error) : std::make_exception_ptr(Error("registration broker flusher stopped"));
    }
    impl->changed.notify_all();
}

bool RegistrationBrokerState::waitForFatal(std::stop_token stopToken)
{
    std::unique_lock lock{impl->mutex};
    impl->changed.wait(lock, stopToken, [&] { return bool(impl->fatalError); });
    return bool(impl->fatalError);
}

void RegistrationBrokerState::barrier(BrokerSequence through)
{
    std::unique_lock lock{impl->mutex};
    impl->barrierCount = addBytes(impl->barrierCount, 1);
    if (through > impl->lastAccepted)
        throw Error("registration barrier targets a sequence that has not been accepted");
    if (through <= impl->lastFlushed)
        return;
    if (impl->fatalError)
        impl->rethrowFatal();
    if (impl->quiescing)
        throw Error("registration broker is quiescing");
    impl->forcedThrough = std::max(impl->forcedThrough, through);
    impl->requestFlush();
    impl->changed.wait(lock, [&] { return impl->lastFlushed >= through || impl->fatalError || impl->quiescing; });
    if (impl->lastFlushed >= through)
        return;
    if (impl->fatalError)
        impl->rethrowFatal();
    throw Error("registration broker quiesced before the barrier completed");
}

void RegistrationBrokerState::quiesce()
{
    std::lock_guard lock{impl->mutex};
    if (!impl->quiescing) {
        impl->quiescing = true;
        impl->forcedThrough = impl->lastAccepted;
        impl->requestFlush();
    } else {
        impl->changed.notify_all();
    }
}

void RegistrationBrokerState::quiesceAndDrain()
{
    std::unique_lock lock{impl->mutex};
    if (!impl->quiescing)
        impl->quiescing = true;
    auto target = impl->lastAccepted;
    impl->forcedThrough = std::max(impl->forcedThrough, target);
    impl->requestFlush();
    impl->changed.wait(lock, [&] {
        return impl->fatalError
               || (impl->activeReservations == 0 && impl->lastFlushed >= target && impl->queue.empty()
                   && impl->selectedThrough == 0 && impl->paths.empty() && impl->referrers.empty()
                   && impl->validDerivers.empty() && impl->derivationOutputs.empty() && impl->hashCandidates.empty()
                   && impl->realisations.empty() && impl->signatureUnions.empty());
    });
    if (impl->fatalError)
        impl->rethrowFatal();
}

uint64_t RegistrationBrokerState::beginMaintenance()
{
    std::unique_lock lock{impl->mutex};
    impl->checkAdmissionState();
    ++impl->maintenanceWaiters;
    impl->requestFlush();
    bool waiting = true;
    bool owner = false;

    try {
        impl->changed.wait(lock, [&] { return impl->fatalError || impl->quiescing || !impl->maintenanceOwner; });
        impl->checkAdmissionState();
        --impl->maintenanceWaiters;
        waiting = false;
        impl->maintenanceOwner = true;
        owner = true;
        impl->requestFlush();

        impl->changed.wait(lock, [&] { return impl->fatalError || impl->quiescing || impl->activeReservations == 0; });
        impl->checkAdmissionState();
        auto target = impl->lastAccepted;
        impl->forcedThrough = std::max(impl->forcedThrough, target);
        impl->requestFlush();
        impl->changed.wait(lock, [&] {
            return impl->fatalError || impl->quiescing || (impl->lastFlushed >= target && impl->queue.empty());
        });
        impl->checkAdmissionState();

        auto token = impl->nextMaintenanceToken++;
        if (token == 0)
            throw Error("registration broker maintenance token space exhausted");
        impl->maintenanceToken = token;
        impl->maintenanceCount = addBytes(impl->maintenanceCount, 1);
        return token;
    } catch (...) {
        if (waiting)
            --impl->maintenanceWaiters;
        if (owner) {
            impl->maintenanceToken.reset();
            impl->maintenanceOwner = false;
        }
        impl->changed.notify_all();
        throw;
    }
}

void RegistrationBrokerState::endMaintenance(uint64_t token)
{
    std::lock_guard lock{impl->mutex};
    if (!impl->maintenanceOwner || !impl->maintenanceToken || *impl->maintenanceToken != token)
        throw Error("invalid registration broker maintenance token");
    impl->maintenanceToken.reset();
    impl->maintenanceOwner = false;
    impl->changed.notify_all();
}

RegistrationBrokerStats RegistrationBrokerState::getStats() const
{
    std::lock_guard lock{impl->mutex};
    return {
        .epoch = impl->epoch,
        .lastAcceptedSequence = impl->lastAccepted,
        .lastFlushedSequence = impl->lastFlushed,
        .pendingCommands = impl->queue.size(),
        .pendingBytes = impl->pendingBytes,
        .acceptedCommands = impl->acceptedCommands,
        .acceptedPathOperations = impl->acceptedPathOperations,
        .committedTransactions = impl->committedTransactions,
        .committedCommands = impl->committedCommands,
        .committedPathOperations = impl->committedPathOperations,
        .committedBytes = impl->committedBytes,
        .maxTransactionPathOperations = impl->maxTransactionPathOperations,
        .maxTransactionBytes = impl->maxTransactionBytes,
        .maxPendingBytes = impl->maxPendingBytes,
        .totalDurabilityLatencyMicroseconds = impl->totalDurabilityLatencyMicroseconds,
        .maxDurabilityLatencyMicroseconds = impl->maxDurabilityLatencyMicroseconds,
        .busyRetryCount = impl->busyRetryCount,
        .busyRetryDelayMilliseconds = impl->busyRetryDelayMilliseconds,
        .barrierCount = impl->barrierCount,
        .maintenanceCount = impl->maintenanceCount,
        .fatal = bool(impl->fatalError),
    };
}

uint64_t RegistrationBrokerState::blockedAdmissions() const
{
    std::lock_guard lock{impl->mutex};
    return impl->blockedAdmissionCount;
}

} // namespace nix
