#include "nix/store/build/derived-output-goal.hh"
#include "nix/store/build/build-trace-trampoline-goal.hh"
#include "nix/store/build/worker.hh"
#include "nix/store/derivations.hh"
#include "nix/store/proto-counters.hh"
#include "nix/util/util.hh"
#include "nix/util/environment-variables.hh"

#include <atomic>
#include <cstdlib>
#include <fstream>
#include <mutex>
#include <unordered_map>

namespace nix {

/* PROTOTYPE (NIX_PROTO_GOAL_MEMO_FILE=<path>, default off): CROSS-INVOCATION
   memo of (derived-output chain -> output path), consulted at the top of
   DerivedOutputGoal — the per-(drv, output) resolution goal every outputOf
   reference funnels through. A hit skips the entire build-trace /
   producer-goal recursion for that chain.

   Why here and nowhere else: three levers aimed at other layers
   (RESOLVE_GOAL_MEMO in misc.cc, RESOLVE_CACHE and DRV_CACHE in
   outputs-query/store-api) all measured UNREACHED on this rig — reachability
   counters proved the goal engine is the only live resolution route, and the
   88.8k-edge leaf profile puts 28-35% of the run in Goal::work() towers that
   exist only to re-derive facts the previous invocation already knew
   (docs/notes/tramp-floor-optimisation-queue.md).

   Soundness: the key is the NESTED derived-path string; drv paths are
   content-addressed, so a change to ANY derivation in the chain changes the
   key. Staleness therefore reduces to deletion, guarded by isValidPath on
   every hit (stale entries self-erase) — the standing cache doctrine: in a
   CA store, existence-at-use subsumes invalidation. Values are only ever
   recorded from a SUCCESSFUL resolution. TSV file, load-once, dirty-flushed
   at exit via tmp+rename; single-writer rigs need nothing more, concurrent
   writers at worst lose entries (it is a cache). */
namespace {

std::mutex goalMemoMx;
std::unordered_map<std::string, std::string> goalMemo;
bool goalMemoLoaded = false;
std::atomic<bool> goalMemoDirty{false};

const std::string & goalMemoPath()
{
    static const std::string p = getEnv("NIX_PROTO_GOAL_MEMO_FILE").value_or("");
    return p;
}

void goalMemoFlush()
{
    if (goalMemoPath().empty() || !goalMemoDirty.load())
        return;
    std::lock_guard<std::mutex> lk(goalMemoMx);
    auto tmp = goalMemoPath() + ".tmp";
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        for (auto & [k, v] : goalMemo)
            f << k << '\t' << v << '\n';
    }
    std::rename(tmp.c_str(), goalMemoPath().c_str());
    goalMemoDirty.store(false);
}

/** Caller must hold goalMemoMx. */
void goalMemoLoad()
{
    if (goalMemoLoaded)
        return;
    goalMemoLoaded = true;
    std::atexit(goalMemoFlush);
    std::ifstream f(goalMemoPath(), std::ios::binary);
    std::string line;
    while (std::getline(f, line)) {
        auto tab = line.find('\t');
        if (tab != std::string::npos)
            goalMemo.emplace(line.substr(0, tab), line.substr(tab + 1));
    }
}

std::optional<std::string> goalMemoLookup(const std::string & key)
{
    if (goalMemoPath().empty())
        return std::nullopt;
    NIX_PROTO_COUNT(goalMemoLook);
    std::lock_guard<std::mutex> lk(goalMemoMx);
    goalMemoLoad();
    if (auto it = goalMemo.find(key); it != goalMemo.end())
        return it->second;
    return std::nullopt;
}

void goalMemoErase(const std::string & key)
{
    std::lock_guard<std::mutex> lk(goalMemoMx);
    goalMemo.erase(key);
    goalMemoDirty.store(true);
}

void goalMemoRecord(const std::string & key, std::string value)
{
    if (goalMemoPath().empty())
        return;
    NIX_PROTO_COUNT(goalMemoIns);
    std::lock_guard<std::mutex> lk(goalMemoMx);
    goalMemoLoad();
    goalMemo.insert_or_assign(key, std::move(value));
    goalMemoDirty.store(true);
}

} // anonymous namespace

DerivedOutputGoal::DerivedOutputGoal(const SingleDerivedPath::Built & id, Worker & worker, BuildMode buildMode)
    : Goal{worker, init()}
    , id{id}
    , buildMode{buildMode}
{
    name = fmt("getting derived output '%s'", id.to_string(worker.store));
    trace("created");
}

static StorePath pathPartOfReq(const SingleDerivedPath & req)
{
    return std::visit(
        overloaded{
            [&](const SingleDerivedPath::Opaque & bo) { return bo.path; },
            [&](const SingleDerivedPath::Built & bfd) { return pathPartOfReq(*bfd.drvPath); },
        },
        req.raw());
}

std::string DerivedOutputGoal::key()
{
    return "do$" + std::string(pathPartOfReq(*id.drvPath).name()) + "$" + id.to_string(worker.store);
}

Goal::Co DerivedOutputGoal::init()
{
    trace("init");

    /* Cross-invocation memo (see the file comment). Consulted before ANY
       subgoal; recorded at every successful exit. */
    auto memoKey = id.to_string(worker.store);
    if (auto cached = goalMemoLookup(memoKey)) {
        bool usable = false;
        try {
            auto p = worker.store.parseStorePath(*cached);
            if (worker.store.isValidPath(p)) {
                outputPath = std::move(p);
                usable = true;
            }
        } catch (BadStorePath &) {
            /* A corrupt entry is just a cache entry: drop it below. */
        }
        if (usable) {
            NIX_PROTO_COUNT(goalMemoHit);
            trace("resolved from cross-invocation goal memo");
            co_return amDone(ecSuccess);
        }
        goalMemoErase(memoKey);
    }
    auto recordMemo = [&]() {
        if (outputPath)
            goalMemoRecord(memoKey, worker.store.printStorePath(*outputPath));
    };

    /* Check if this is an input-addressed derivation with a statically-known
       output path. If so, skip build trace lookup and build directly. */
    bool usesBuildTrace = true;
    if (auto * opaque = std::get_if<SingleDerivedPath::Opaque>(&*id.drvPath)) {
        for (auto * drvStore : {&worker.evalStore, &worker.store}) {
            if (drvStore->isValidPath(opaque->path)) {
                /* Memoised: read-only here (`outputsAndOptPaths`, `type`), and
                   one goal exists per (drvPath, output), so a multi-output
                   derivation was parsed and copied once per output. */
                auto drv = drvStore->readDerivationCached(opaque->path);
                auto outputs = outputsAndOptPaths(*drv, worker.store);
                if (auto * output = get(outputs, id.output)) {
                    if (output->second) {
                        /* Output path is statically known (input-addressed).
                           Check if it already exists. */
                        if (worker.store.isValidPath(*output->second)) {
                            trace("output already exists");
                            outputPath = *output->second;
                            recordMemo();
                            co_return amDone(ecSuccess);
                        }
                        /* Input-addressed, but output doesn't exist. Build it. */
                        trace("input-addressed derivation, skipping build trace");
                        usesBuildTrace = false;
                    } else if (type(*drv).isImpure()) {
                        /* Impure derivation without static output path.
                           Check local realisation database directly. */
                        auto outputId = DrvOutput{opaque->path, id.output};
                        if (auto realisation = worker.store.queryRealisation(outputId)) {
                            if (worker.store.isValidPath(realisation->outPath)) {
                                trace("impure derivation already built");
                                outputPath = realisation->outPath;
                                recordMemo();
                                co_return amDone(ecSuccess);
                            }
                        }
                        /* No existing realisation found, or output missing. Build it. */
                        trace("impure derivation, skipping build trace");
                        usesBuildTrace = false;
                    }
                }
                break;
            }
        }
    }

    if (usesBuildTrace) {
        /* Try to look up the realisation via BuildTraceTrampolineGoal. */
        auto btGoal = worker.makeBuildTraceTrampolineGoal(id);

        co_await await(Goals{upcast_goal(btGoal)});

        if (btGoal->outputInfo) {
            /* Found a realisation! Check if the output is available. */
            trace("found realisation via build trace lookup");
            outputPath = btGoal->outputInfo->outPath;

            /* Check if the output path exists locally or in any substitutor. */
            if (worker.store.isValidPath(*outputPath)) {
                trace("realisation found, and output is known to exist in default store");
                recordMemo();
                co_return amDone(ecSuccess);
            }

            for (auto & sub : worker.getSubstituters()) {
                if (sub->isValidPath(*outputPath)) {
                    trace(
                        fmt("realisation found, and output is known to exist in substitutor '%s'",
                            sub->config.getHumanReadableURI()));
                    recordMemo();
                    co_return amDone(ecSuccess);
                }
            }

            trace("realisation found but output not available, falling back to building");
        } else {
            trace("no realisation found, falling back to building");
        }
    }

    /* Reset counters since we're starting a fresh build attempt. */
    nrFailed = 0;
    nrNoSubstituters = 0;

    /* No realisation found. Fall back to building via DerivationGoal.
       We use makeGoal which will create a DerivationTrampolineGoal,
       which handles getting the derivation and building it. */
    auto buildGoal = worker.makeGoal(
        DerivedPath::Built{
            .drvPath = id.drvPath,
            .outputs = OutputsSpec::Names{id.output},
        },
        buildMode);

    buildGoal->preserveFailure = true;

    co_await await(Goals{buildGoal});

    trace("build goal finished");

    /* Propagate the build result so that any failure info (e.g. hash
       mismatch errors) is available for logging by amDone. */
    buildResult = buildGoal->buildResult;

    /* Extract the output path from the build result. */
    if (auto * successP = buildResult.tryGetSuccess()) {
        if (auto * realisation = get(successP->builtOutputs, id.output)) {
            outputPath = realisation->outPath;
        }
    }

    if (buildGoal->exitCode == ecSuccess)
        recordMemo();
    co_return amDone(buildGoal->exitCode);
}

} // namespace nix
