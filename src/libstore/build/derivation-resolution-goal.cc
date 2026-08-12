#include "nix/store/build/derivation-resolution-goal.hh"
#include "nix/store/build/derived-output-goal.hh"
#include "nix/store/build/worker.hh"
#include "nix/util/util.hh"

#include <nlohmann/json.hpp>

#include <array>

namespace nix {

DerivationResolutionGoal::DerivationResolutionGoal(
    const StorePath & drvPath, ref<const Derivation> drv, Worker & worker, BuildMode buildMode)
    : Goal(worker, resolveDerivation())
    , drvPath(drvPath)
    , drv(std::move(drv))
    , buildMode{buildMode}
{
    name = fmt("resolving derivation '%s'", worker.store.printStorePath(drvPath));
    trace("created");
}

std::string DerivationResolutionGoal::key()
{
    return "dc$" + std::string(drvPath.name()) + "$" + worker.store.printStorePath(drvPath);
}

Goal::Co DerivationResolutionGoal::resolveDerivation()
{
    Goals waitees;

    /**
     * Map from output deriving path to the DerivedOutputGoal
     * that will get its realisation (either from build trace lookup or by building).
     */
    std::map<SingleDerivedPath::Built, std::shared_ptr<DerivedOutputGoal>> inputGoals;

    for (const auto & input : drv->inputs) {
        std::visit(
            overloaded{
                [&](const SingleDerivedPath::Opaque &) {
                    /* Source paths don't need to be waited on */
                },
                [&](const SingleDerivedPath::Built & built) {
                    /* Ensure that pure, non-fixed-output derivations don't
                       depend on impure derivations. */
                    if (experimentalFeatureSettings.isEnabled(Xp::ImpureDerivations) && !type(*drv).isImpure()
                        && !type(*drv).isFixed()) {
                        /* For a dynamic derivation input, this checks the
                           root derivation the chain is ultimately built
                           from. */
                        auto & inputDrvPath = built.drvPath->getBaseStorePath();
                        auto inputDrv = worker.evalStore.readDerivation(inputDrvPath);
                        if (type(inputDrv).isImpure())
                            throw Error(
                                "pure derivation '%s' depends on impure derivation '%s'",
                                worker.store.printStorePath(drvPath),
                                worker.store.printStorePath(inputDrvPath));
                    }

                    /* One resolution goal per (input derivation, output),
                       worker-cached, instead of a build goal per input
                       derivation: the realisation is looked up in the build
                       trace first and only built if that misses. Since
                       `inputs` is flat, a dynamic-derivation input is just an
                       input whose `drvPath` is itself `Built`, so no recursive
                       descent is needed here. */
                    auto g = worker.makeDerivedOutputGoal(built, buildMode == bmRepair ? bmRepair : bmNormal);
                    inputGoals.insert_or_assign(built, g);
                    waitees.insert(upcast_goal(g));
                }},
            input.raw());
    }

    co_await await(std::move(waitees));

    trace("all inputs realised");

    if (nrFailed != 0) {
        auto msg =
            fmt("Cannot build '%s'.\n"
                "Reason: " ANSI_RED "%d %s failed" ANSI_NORMAL ".",
                Magenta(worker.store.printStorePath(drvPath)),
                nrFailed,
                nrFailed == 1 ? "dependency" : "dependencies");
        msg += showKnownOutputs(worker.store, *drv);
        co_return doneFailure(
            ecFailed,
            BuildResult::Failure{{
                .status = BuildResult::Failure::DependencyFailed,
                .msg = HintFmt(msg),
            }});
    }

    /* Gather information necessary for computing the closure and/or
       running the build hook. */

    /* Determine the full set of input paths. */

    /* First, the input derivations. */
    auto & fullDrv = *drv;

    if (derivation::shouldResolve(fullDrv)) {
        experimentalFeatureSettings.require(Xp::CaDerivations);

        /* We are be able to resolve this derivation based on the
           now-known results of dependencies. If so, we become a
           stub goal aliasing that resolved derivation goal. */

        auto attempt = tryResolve(
            fullDrv,
            worker.store,
            [&](const ref<const SingleDerivedPath> & inputDrvPath, const std::string & outputName) -> std::optional<StorePath> {
                auto mGoal = get(inputGoals, SingleDerivedPath::Built{inputDrvPath, outputName});
                if (!mGoal)
                    return std::nullopt;
                return (*mGoal)->outputPath;
            });

        if (!attempt) {
            /* TODO (impure derivations-induced tech debt) (see below):
               The above attempt should have found it, but because we manage
               inputDrvOutputs statefully, sometimes it gets out of sync with
               the real source of truth (store). So we query the store
               directly if there's a problem. */
            attempt = tryResolve(fullDrv, worker.store, &worker.evalStore);
        }
        assert(attempt);

        auto pathResolved = computeStorePath(worker.store, unresolve(*attempt));

        auto msg =
            fmt("resolved derivation: '%s' -> '%s'",
                worker.store.printStorePath(drvPath),
                worker.store.printStorePath(pathResolved));
        act = std::make_unique<Activity>(
            *logger,
            lvlInfo,
            actBuildWaiting,
            msg,
            std::to_array<Logger::Field>({
                worker.store.printStorePath(drvPath),
                worker.store.printStorePath(pathResolved),
            }));

        resolvedDrv =
            std::make_unique<std::pair<StorePath, BasicDerivation>>(std::move(pathResolved), std::move(*attempt));
    }

    co_return amDone(ecSuccess);
}

} // namespace nix
