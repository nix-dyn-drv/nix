#pragma once
/**
 * THROWAWAY instrumentation for attributing whole-graph dispatch overhead.
 * Enabled by `NIX_PROTO_COUNTERS=1`; zero-cost-ish otherwise (one relaxed atomic
 * increment per site, no formatting).
 *
 * Deterministic counts rather than a sampled profile, deliberately: profiling this
 * workload failed three ways at once -- capped runs lose the profile entirely
 * (samply writes at exit, the timeout kills it first), a fork-heavy tree (9,897
 * threads for 1,639 edges) fragmented the trace down to a ~600 ms window of a 20 s
 * run, and 41% of surviving samples were one unsymbolised address. Call counts are
 * immune to all of that.
 *
 * The question these answer: dispatch overhead grows ~50-100x from early to late
 * dispatches on a whole-graph Chromium run. Is that resolution redundancy (calls per
 * edge GROW with graph size => the fork's resolve memo is the right fix), or
 * accumulated store state (calls per edge FLAT while validity lookups balloon => a
 * memo would do nothing and the fix is elsewhere)?
 */
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>

namespace nix {

struct ProtoCounters
{
    std::atomic<uint64_t> resolveBuilt{0};       ///< resolveDerivedPath(Built) entries
    std::atomic<uint64_t> resolveSingleBuilt{0}; ///< recursive Built branch of the single-path overload
    std::atomic<uint64_t> readDrv{0};            ///< Store::readDerivation (parse happened)
    std::atomic<uint64_t> readDrvCacheHit{0};    ///< readDerivationCached served from memo
    std::atomic<uint64_t> validAsk{0};           ///< Store::isValidPath called
    std::atomic<uint64_t> validUncached{0};      ///< ...and it missed the pathInfo cache
    std::atomic<uint64_t> validUncachedNs{0};    ///< ...and how long those misses took, in total
    std::atomic<uint64_t> seededOnWrite{0};      ///< paths pre-inserted into the cache at registration
    std::atomic<uint64_t> registerCalls{0};      ///< commitPreparedRegistrationCommands calls
    std::atomic<uint64_t> registerNs{0};         ///< ...total time in them (fsync-metadata lands here)
    /* Reachability counters for the two scale-scoped caches: "flat" alone
       cannot distinguish consulted-but-redundant from never-consulted (the
       memo's empty file was the first sighting of the latter). */
    std::atomic<uint64_t> resCacheLook{0};       ///< outputs-query resolveDerivation entered
    std::atomic<uint64_t> resCacheHit{0};        ///< ...served from the process-scoped cache
    std::atomic<uint64_t> resCacheIns{0};        ///< ...inserted into it (shareable results)
    std::atomic<uint64_t> drvInvalidRead{0};     ///< readDerivationCommon invalid-path entries
    std::atomic<uint64_t> drvInvalidHit{0};      ///< ...served from the DRV_CACHE=1 map
    std::atomic<uint64_t> drvInvalidIns{0};      ///< ...inserted into it
    std::atomic<uint64_t> goalMemoLook{0};       ///< DerivedOutputGoal cross-invocation memo lookups
    std::atomic<uint64_t> goalMemoHit{0};        ///< ...validity-checked hits (goal short-circuited)
    std::atomic<uint64_t> goalMemoIns{0};        ///< ...recorded successful resolutions

    static ProtoCounters & get()
    {
        static ProtoCounters c;
        return c;
    }

    static bool enabled()
    {
        static const bool on = std::getenv("NIX_PROTO_COUNTERS") != nullptr;
        return on;
    }

    void dump(const char * why) const
    {
        std::fprintf(
            stderr,
            "PROTO_COUNTERS(%s) resolve_built=%llu resolve_single_built=%llu read_drv=%llu "
            "read_drv_cache_hit=%llu valid_ask=%llu valid_uncached=%llu valid_uncached_ms=%llu "
            "seeded_on_write=%llu register_calls=%llu register_ms=%llu "
            "res_cache=%llu/%llu/%llu drv_invalid=%llu/%llu/%llu goal_memo=%llu/%llu/%llu\n",
            why,
            (unsigned long long) resolveBuilt.load(std::memory_order_relaxed),
            (unsigned long long) resolveSingleBuilt.load(std::memory_order_relaxed),
            (unsigned long long) readDrv.load(std::memory_order_relaxed),
            (unsigned long long) readDrvCacheHit.load(std::memory_order_relaxed),
            (unsigned long long) validAsk.load(std::memory_order_relaxed),
            (unsigned long long) validUncached.load(std::memory_order_relaxed),
            (unsigned long long) (validUncachedNs.load(std::memory_order_relaxed) / 1000000),
            (unsigned long long) seededOnWrite.load(std::memory_order_relaxed),
            (unsigned long long) registerCalls.load(std::memory_order_relaxed),
            (unsigned long long) (registerNs.load(std::memory_order_relaxed) / 1000000),
            (unsigned long long) resCacheLook.load(std::memory_order_relaxed),
            (unsigned long long) resCacheHit.load(std::memory_order_relaxed),
            (unsigned long long) resCacheIns.load(std::memory_order_relaxed),
            (unsigned long long) drvInvalidRead.load(std::memory_order_relaxed),
            (unsigned long long) drvInvalidHit.load(std::memory_order_relaxed),
            (unsigned long long) drvInvalidIns.load(std::memory_order_relaxed),
            (unsigned long long) goalMemoLook.load(std::memory_order_relaxed),
            (unsigned long long) goalMemoHit.load(std::memory_order_relaxed),
            (unsigned long long) goalMemoIns.load(std::memory_order_relaxed));
        std::fflush(stderr);
    }

    /* Dumped at exit AND periodically: a run cut short by a timeout (every Chromium
       cell) would otherwise report nothing, and the periodic lines double as the
       growth-over-time trace that the sampled profiles failed to provide. */
    ~ProtoCounters()
    {
        if (enabled())
            dump("exit");
    }
};

inline void protoCount(std::atomic<uint64_t> & field)
{
    if (!ProtoCounters::enabled())
        return;
    auto n = field.fetch_add(1, std::memory_order_relaxed) + 1;
    /* Keyed on validAsk, NOT resolveBuilt: the first version ticked on
       resolveDerivedPath, which this workload calls exactly ZERO times, so a capped
       Chromium cell produced no dump at all. Tick on the counter that actually
       moves. */
    if (&field == &ProtoCounters::get().validAsk && n % 200000 == 0)
        ProtoCounters::get().dump("tick");
}

/**
 * Accumulate wall time of the enclosing scope. RAII because the timed region has
 * several early returns.
 */
struct ProtoTimeScope
{
    std::atomic<uint64_t> & sink;
    std::chrono::steady_clock::time_point t0;

    explicit ProtoTimeScope(std::atomic<uint64_t> & sink)
        : sink(sink)
    {
        if (ProtoCounters::enabled())
            t0 = std::chrono::steady_clock::now();
    }

    ~ProtoTimeScope()
    {
        if (!ProtoCounters::enabled())
            return;
        sink.fetch_add(
            (uint64_t) std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0)
                .count(),
            std::memory_order_relaxed);
    }
};

} // namespace nix

#define NIX_PROTO_COUNT(f) ::nix::protoCount(::nix::ProtoCounters::get().f)
