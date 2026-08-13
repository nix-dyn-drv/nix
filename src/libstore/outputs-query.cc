#include "nix/store/outputs-query.hh"
#include "nix/store/derivations.hh"
#include "nix/store/realisation.hh"
#include "nix/util/util.hh"
#include "nix/util/environment-variables.hh"
#include "nix/store/proto-counters.hh"

#include <boost/unordered/unordered_flat_map.hpp>

namespace nix {

namespace {

/**
 * Cache mapping an unresolved drv path to its resolved (Derivation, StorePath)
 * pair. Shared across a single top-level resolution call to prevent exponential
 * re-traversal of the closure when many derivations share the same dependencies.
 */
/* Held behind a shared_ptr rather than by value. `resolveDerivation` used to
   return `std::pair<Derivation, StorePath>` BY VALUE, so every call — including
   every cache HIT — deep-copied a Derivation. On a real LLVM leaf incremental
   that copy was 23.2% of the whole run (DerivationT copy ctor inclusive, with
   operator new[] 19.2%), because the derivations being copied carry ~1800
   inputs each and the recursive walk hits the cache once per input.

   Why a shared_ptr and not a const reference into the map: this is an
   open-addressing (flat) map, so any insertion can rehash and invalidate
   references — and resolveDerivation inserts while its callers up the recursion
   still hold what they got back. Heap-stable ownership is what makes returning
   a non-copy safe here. */
using ResolveEntry = std::shared_ptr<const std::pair<Derivation, StorePath>>;

using ResolveCache = boost::unordered_flat_map<StorePath, ResolveEntry>;

/* PROTOTYPE (NIX_PROTO_RESOLVE_CACHE): process-scoped resolution cache — see
   the use site in resolveDerivation. thread_local avoids a lock; resolution
   runs on the build thread so sharing is effectively full. */
static bool protoResolveCacheEnabled()
{
    static const bool enabled = getEnv("NIX_PROTO_RESOLVE_CACHE").value_or("") == "1";
    return enabled;
}

static ResolveCache & protoBuildScopedResolveCache()
{
    static thread_local ResolveCache cache;
    return cache;
}

/**
 * Cache mapping a resolved derivation output to its realisation output path.
 */
using RealisationCache = boost::unordered_flat_map<DrvOutput, std::optional<StorePath>>;

/* Forward declaration so resolveSingleDerivedPath can call it. */
static std::optional<StorePath> deepQueryPartialDerivationOutputImpl(
    Store & store,
    const StorePath & drvPath,
    const std::string & outputName,
    Store * evalStore_,
    QueryRealisationFun & queryRealisation,
    ResolveCache & cache,
    RealisationCache & resCache);

/**
 * Resolve a `SingleDerivedPath` to a concrete store path.
 *
 * For `Opaque` paths this is trivial. For `Built` paths (dynamic
 * derivations), recursively resolve the inner path and query its
 * output.
 *
 * @param queryRealisation must already be initialized (not empty)
 */
static std::optional<StorePath> resolveSingleDerivedPath(
    Store & store,
    const SingleDerivedPath & path,
    Store * evalStore_,
    QueryRealisationFun & queryRealisation,
    ResolveCache & cache,
    RealisationCache & resCache)
{
    return std::visit(
        overloaded{
            [](const SingleDerivedPath::Opaque & opaque) -> std::optional<StorePath> { return opaque.path; },
            [&](const SingleDerivedPath::Built & built) -> std::optional<StorePath> {
                auto innerPath =
                    resolveSingleDerivedPath(store, *built.drvPath, evalStore_, queryRealisation, cache, resCache);
                if (!innerPath)
                    return std::nullopt;
                return deepQueryPartialDerivationOutputImpl(
                    store, *innerPath, built.output, evalStore_, queryRealisation, cache, resCache);
            },
        },
        path.raw());
}

/**
 * Resolve a derivation and compute its store path, with memoization.
 *
 * Results are stored in `cache` (keyed on the unresolved `drvPath`) so that
 * each derivation in the closure is resolved at most once per top-level call,
 * preventing the exponential re-traversal that would otherwise occur for
 * content-addressed derivation closures.
 *
 * @param queryRealisation must already be initialized (not empty)
 */
static ResolveEntry resolveDerivation(
    Store & store,
    const StorePath & drvPath,
    Store * evalStore_,
    QueryRealisationFun & queryRealisation,
    ResolveCache & cache,
    RealisationCache & resCache)
{
    NIX_PROTO_COUNT(resCacheLook);
    auto it = cache.find(drvPath);
    if (it != cache.end())
        return it->second;

    /* PROTOTYPE (NIX_PROTO_RESOLVE_CACHE=1, default off): build-scoped
       resolution memoization. The `cache` above is stack-local to each
       top-level entry point, so it kills the intra-call exponential but gives
       zero cross-edge sharing: in a large dynamic dispatch every edge's
       outputOf opens a fresh call with an empty cache, so each shared producer
       is re-read, re-resolved and re-computeStorePath'd once per referencing
       edge. Hoisting it to process scope makes a unique unresolved drvPath
       resolve at most once. Only fully-resolved entries are stored (see the
       shouldResolve guard below) — an attempt made before a drv's inputs are
       realised must not poison the shared cache. Port of res-fix-lean
       2e59f6eb3. */
    if (protoResolveCacheEnabled()) {
        auto & shared = protoBuildScopedResolveCache();
        auto sit = shared.find(drvPath);
        if (sit != shared.end()) {
            NIX_PROTO_COUNT(resCacheHit);
            cache.emplace(drvPath, sit->second);
            return sit->second;
        }
    }

    auto & evalStore = evalStore_ ? *evalStore_ : store;

    Derivation drv = evalStore.readInvalidDerivation(drvPath);
    if (shouldResolve(drv)) {
        /* Without a custom queryRealisation, we could just use
           tryResolve(drv, store, &evalStore). But we need to use the
           callback variant to ensure all realisation queries go
           through queryRealisation. */
        auto resolvedDrv = tryResolve(
            drv,
            store,
            [&](const ref<const SingleDerivedPath> & depDrvPath,
                const std::string & depOutputName) -> std::optional<StorePath> {
                auto concreteDrvPath =
                    resolveSingleDerivedPath(store, *depDrvPath, evalStore_, queryRealisation, cache, resCache);
                if (!concreteDrvPath)
                    return std::nullopt;
                return deepQueryPartialDerivationOutputImpl(
                    store, *concreteDrvPath, depOutputName, evalStore_, queryRealisation, cache, resCache);
            });
        if (resolvedDrv)
            drv = unresolve(*resolvedDrv);
    }

    auto resolvedDrvPath = computeStorePath(store, drv);
    /* Read `shouldResolve` BEFORE handing `drv` to the entry: the pair now takes
       ownership by move, so the old post-hoc `!shouldResolve(drv)` check would
       be reading a moved-from derivation. */
    const bool shareable = !shouldResolve(drv);
    auto result = std::make_shared<const std::pair<Derivation, StorePath>>(std::move(drv), std::move(resolvedDrvPath));
    cache.emplace(drvPath, result);
    /* Only share fully-resolved results across calls (see above). NOT
       `!drv.shouldResolve()` as in the original port — `drv` was just moved
       into `result`, which is exactly the moved-from hazard the `shareable`
       flag above exists to avoid. */
    if (protoResolveCacheEnabled() && shareable) {
        NIX_PROTO_COUNT(resCacheIns);
        protoBuildScopedResolveCache().emplace(drvPath, result);
    }
    return result;
}

void queryPartialDerivationOutputMapCA(
    Store & store,
    const StorePath & drvPath,
    const Derivation & drv,
    std::map<std::string, std::optional<StorePath>> & outputs,
    QueryRealisationFun queryRealisation,
    RealisationCache & resCache)
{
    if (!queryRealisation)
        queryRealisation = [&store](const DrvOutput & o) { return store.queryRealisation(o); };

    for (auto & [outputName, _] : drv.outputs) {
        DrvOutput id{drvPath, outputName};
        auto it = resCache.find(id);
        if (it != resCache.end()) {
            outputs.insert_or_assign(outputName, it->second);
            continue;
        }

        auto realisation = queryRealisation(id);
        std::optional<StorePath> outPath = realisation ? std::optional{realisation->outPath} : std::nullopt;
        resCache.emplace(id, outPath);

        if (outPath) {
            outputs.insert_or_assign(outputName, *outPath);
        } else {
            outputs.insert({outputName, std::nullopt});
        }
    }
}

/**
 * Internal implementation of deepQueryPartialDerivationOutput that accepts a
 * shared ResolveCache and RealisationCache, allowing memoization across recursive calls.
 */
static std::optional<StorePath> deepQueryPartialDerivationOutputImpl(
    Store & store,
    const StorePath & drvPath,
    const std::string & outputName,
    Store * evalStore_,
    QueryRealisationFun & queryRealisation,
    ResolveCache & cache,
    RealisationCache & resCache)
{
    auto & evalStore = evalStore_ ? *evalStore_ : store;

    auto staticResult = evalStore.queryStaticPartialDerivationOutput(drvPath, outputName);
    if (staticResult || !experimentalFeatureSettings.isEnabled(Xp::CaDerivations))
        return staticResult;

    auto entry = resolveDerivation(store, drvPath, evalStore_, queryRealisation, cache, resCache);
    const auto & drv = entry->first;
    const auto & resolvedDrvPath = entry->second;

    if (drv.outputs.count(outputName) == 0)
        throw Error("derivation '%s' does not have an output named '%s'", store.printStorePath(drvPath), outputName);

    DrvOutput id{resolvedDrvPath, outputName};
    auto it = resCache.find(id);
    if (it != resCache.end())
        return it->second;

    auto realisation = queryRealisation(id);
    std::optional<StorePath> outPath = realisation ? std::optional{realisation->outPath} : std::nullopt;
    resCache.emplace(id, outPath);
    return outPath;
}

} // namespace

void queryPartialDerivationOutputMapCA(
    Store & store,
    const StorePath & drvPath,
    const Derivation & drv,
    std::map<std::string, std::optional<StorePath>> & outputs,
    QueryRealisationFun queryRealisation)
{
    RealisationCache resCache;
    queryPartialDerivationOutputMapCA(store, drvPath, drv, outputs, queryRealisation, resCache);
}

std::map<std::string, std::optional<StorePath>> deepQueryPartialDerivationOutputMap(
    Store & store, const StorePath & drvPath, Store * evalStore_, QueryRealisationFun queryRealisation)
{
    auto & evalStore = evalStore_ ? *evalStore_ : store;

    if (!queryRealisation)
        queryRealisation = [&store](const DrvOutput & o) { return store.queryRealisation(o); };

    auto outputs = evalStore.queryStaticPartialDerivationOutputMap(drvPath);

    if (!experimentalFeatureSettings.isEnabled(Xp::CaDerivations))
        return outputs;

    ResolveCache cache;
    RealisationCache resCache;
    auto entry = resolveDerivation(store, drvPath, evalStore_, queryRealisation, cache, resCache);
    queryPartialDerivationOutputMapCA(store, entry->second, entry->first, outputs, queryRealisation, resCache);

    return outputs;
}

OutputPathMap deepQueryDerivationOutputMap(
    Store & store, const StorePath & drvPath, Store * evalStore, QueryRealisationFun queryRealisation)
{
    auto resp = deepQueryPartialDerivationOutputMap(store, drvPath, evalStore, std::move(queryRealisation));
    OutputPathMap result;
    for (auto & [outName, optOutPath] : resp) {
        if (!optOutPath)
            throw MissingRealisation(store, drvPath, outName);
        result.insert_or_assign(outName, *optOutPath);
    }
    return result;
}

std::optional<StorePath> deepQueryPartialDerivationOutput(
    Store & store,
    const StorePath & drvPath,
    const std::string & outputName,
    Store * evalStore_,
    QueryRealisationFun queryRealisation)
{
    if (!queryRealisation)
        queryRealisation = [&store](const DrvOutput & o) { return store.queryRealisation(o); };

    ResolveCache cache;
    RealisationCache resCache;
    return deepQueryPartialDerivationOutputImpl(
        store, drvPath, outputName, evalStore_, queryRealisation, cache, resCache);
}

} // namespace nix
