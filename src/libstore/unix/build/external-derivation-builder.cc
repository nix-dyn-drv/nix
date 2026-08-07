#include "derivation-builder-impl.hh"
#include "nix/store/build/child.hh"
#include "nix/store/globals.hh"
#include "nix/util/terminal.hh"

#include <fcntl.h>
#include <termios.h>

namespace nix {

namespace {

struct ExternalDerivationBuilder : DerivationBuilderImpl
{
    ExternalBuilder externalBuilder;
    SocketExternalBuilderPool & socketPool;

    ExternalDerivationBuilder(
        LocalStore & store,
        std::shared_ptr<DerivationBuilderCallbacks> miscMethods,
        DerivationBuilderParams params,
        ExternalBuilder externalBuilder,
        SocketExternalBuilderPool & socketPool)
        : DerivationBuilderImpl(store, miscMethods, std::move(params))
        , externalBuilder(std::move(externalBuilder))
        , socketPool(socketPool)
    {
        experimentalFeatureSettings.require(Xp::ExternalBuilders);
        socketExternalBuilderPool = &socketPool;
    }

    std::filesystem::path tmpDirInSandbox() override
    {
        /* In a sandbox, for determinism, always use the same temporary
           directory. */
        return "/build";
    }

    void setBuildTmpDir() override
    {
        tmpDir = topTmpDir / "build";
        createDir(tmpDir, 0700);
    }

    void startChild() override
    {
        if (drvOptions.getRequiredSystemFeatures(drv).count("recursive-nix"))
            throw Error("'recursive-nix' is not supported yet by external derivation builders");

        if (!externalBuilder.socket.empty()) {
            if (usingSubmitted && externalBuilder.protocol != "external-build-v2")
                throw Error("builder-rpc-v0 socket external builds require external-build-v2");
            if (usingSubmitted && (drv.outputs.size() != 1 || !drv.outputs.contains("out")))
                throw Error("socket submitted builds require exactly one output named 'out'");
            if (buildUser)
                throw Error("build users are not supported by socket-native external builders yet");

            PersistentBuildRequest request{
                .requestId = 0,
                .derivationName = drv.name,
                .outputName = usingSubmitted ? "out" : "",
                .argv = {drv.builder},
                .environment = {},
                .cwd = tmpDir.native(),
                .inputPaths = {},
                .scratchOutputs = {},
                .topTmpDir = topTmpDir.native(),
                .tmpDirInSandbox = tmpDirInSandbox().native(),
                .storeDir = store.storeDir,
                .realStoreDir = store.config->realStoreDir.get().string(),
                .system = drv.platform,
            };
            for (auto & arg : drv.args)
                request.argv.push_back(rewriteStrings(arg, inputRewrites));
            for (auto & [name, value] : env)
                request.environment.emplace_back(name, rewriteStrings(value, inputRewrites));

            static const bool leanManifest =
                graduatedProtoEnabled(settings.externalBuilderLeanManifest, "NIX_PROTO_EXTB_LEAN_MANIFEST");
            if (!leanManifest)
                for (auto & input : inputPaths)
                    request.inputPaths.push_back(store.printStorePath(input));
            if (!usingSubmitted)
                for (auto & [name, output] : scratchOutputs)
                    request.scratchOutputs.emplace_back(name, store.printStorePath(output));

            std::string slaveName = getPtsName(builderOut.get());
            AutoCloseFD slave{open(slaveName.c_str(), O_RDWR | O_NOCTTY | O_CLOEXEC)};
            if (!slave)
                throw SysError("opening pseudoterminal slave for socket-native external builder");
            struct termios term;
            if (tcgetattr(slave.get(), &term))
                throw SysError("getting pseudoterminal attributes");
            cfmakeraw(&term);
            if (tcsetattr(slave.get(), TCSANOW, &term))
                throw SysError("putting pseudoterminal into raw mode");

            socketExternalBuild =
                socketPool.submit(externalBuilder.socket, externalBuilder.protocol, std::move(request), slave.get());
            return;
        }

        auto json = nlohmann::json::object();

        json.emplace("version", 1);
        json.emplace("builder", drv.builder);
        {
            auto l = nlohmann::json::array();
            for (auto & i : drv.args)
                l.push_back(rewriteStrings(i, inputRewrites));
            json.emplace("args", std::move(l));
        }
        {
            auto j = nlohmann::json::object();
            for (auto & [name, value] : env)
                j.emplace(name, rewriteStrings(value, inputRewrites));
            json.emplace("env", std::move(j));
        }
        json.emplace("topTmpDir", topTmpDir.native());
        json.emplace("tmpDir", tmpDir.native());
        json.emplace("tmpDirInSandbox", tmpDirInSandbox().native());
        json.emplace("storeDir", store.storeDir);
        json.emplace("realStoreDir", store.config->realStoreDir.get());
        json.emplace("system", drv.platform);
        /* NIX_PROTO_EXTB_LEAN_MANIFEST=1: omit inputPaths from build.json.
           The closure can be ~900 paths per build with header-farm inputs and
           the nix-ninja shim never reads the field; serializing it is pure
           overhead on every build. */
        static const bool leanManifest =
            graduatedProtoEnabled(settings.externalBuilderLeanManifest, "NIX_PROTO_EXTB_LEAN_MANIFEST");
        if (!leanManifest) {
            auto l = nlohmann::json::array();
            for (auto & i : inputPaths)
                l.push_back(store.printStorePath(i));
            json.emplace("inputPaths", std::move(l));
        }
        {
            auto l = nlohmann::json::object();
            for (auto & i : scratchOutputs)
                l.emplace(i.first, store.printStorePath(i.second));
            json.emplace("outputs", std::move(l));
        }

        // TODO(cole-h): writing this to stdin is too much effort right now, if we want to revisit
        // that, see this comment by Eelco about how to make it not suck:
        // https://github.com/DeterminateSystems/nix-src/pull/141#discussion_r2205493257
        auto jsonFile = std::filesystem::path{topTmpDir} / "build.json";
        writeFile(jsonFile, json.dump());

        pid = startProcess([&]() {
            openSlave();
            try {
                commonChildInit();

                Strings args = {externalBuilder.program};

                if (!externalBuilder.args.empty()) {
                    args.insert(args.end(), externalBuilder.args.begin(), externalBuilder.args.end());
                }

                args.insert(args.end(), jsonFile);

                if (chdir(tmpDir.c_str()) == -1)
                    throw SysError("changing into %1%", PathFmt(tmpDir));

                chownToBuilder(topTmpDir);

                setUser();

                debug("executing external builder: %s", concatStringsSep(" ", args));
                execv(externalBuilder.program.c_str(), stringsToCharPtrs(args).data());

                throw SysError("executing %s", PathFmt(externalBuilder.program));
            } catch (...) {
                handleChildException(true);
                _exit(1);
            }
        });
    }
};

} // namespace

DerivationBuilderUnique makeExternalDerivationBuilder(
    LocalStore & store,
    std::shared_ptr<DerivationBuilderCallbacks> miscMethods,
    DerivationBuilderParams params,
    const ExternalBuilder & handler,
    SocketExternalBuilderPool & socketPool)
{
    return DerivationBuilderUnique(
        new ExternalDerivationBuilder(store, miscMethods, std::move(params), handler, socketPool));
}

} // namespace nix
