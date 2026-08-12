#include <gtest/gtest.h>

#include <fstream>

#include "nix/store/derivation/aterm.hh"
#include "nix/store/derivations.hh"
#include "nix/store/local-store.hh"
#include "nix/store/registration-command.hh"
#include "nix/store/store-open.hh"
#include "nix/store/tests/libstore.hh"
#include "nix/util/file-system.hh"
#include "nix/util/hash.hh"

namespace nix {
namespace {

class TemporaryLocalStore
{
public:
    std::filesystem::path root = createTempDir();
    AutoDelete deleteRoot{root, true};
    ref<LocalStore> store;

    TemporaryLocalStore()
        : store(openStore(fmt("local?root=%s", root.string())).cast<LocalStore>())
    {
    }
};

ValidPathInfo ordinaryPathInfo(const LocalStore & store, std::string_view name)
{
    return ValidPathInfo{
        StorePath::random(std::string{name}),
        UnkeyedValidPathInfo(store, hashString(HashAlgorithm::SHA256, name)),
    };
}

Signature signature(std::string keyName, char byte)
{
    return {.keyName = std::move(keyName), .sig = std::string(64, byte)};
}

ValidPathInfo
caPathInfo(const LocalStore & store, std::string_view name, ContentAddressWithReferences ca, time_t registrationTime)
{
    auto info = ValidPathInfo::makeFromCA(
        store, name, std::move(ca), hashString(HashAlgorithm::SHA256, std::string{"nar-"} + std::string{name}));
    info.registrationTime = registrationTime;
    info.narSize = 100 + name.size();
    return info;
}

std::vector<std::string> registrationRows(const LocalStore & store)
{
    SQLite db(store.dbDir / "db.sqlite", {.mode = SQLiteOpenMode::NoCreate, .useWAL = settings.useSQLiteWAL});
    SQLiteStmt query{
        db,
        R"SQL(
          select 'ValidPaths', path, hash, cast(registrationTime as text), ifnull(deriver, ''),
                 ifnull(cast(narSize as text), ''), ifnull(cast(ultimate as text), ''),
                 ifnull(sigs, ''), ifnull(ca, '')
            from ValidPaths
          union all
          select 'Refs', referrerPath.path, referencePath.path, '', '', '', '', '', ''
            from Refs
            join ValidPaths as referrerPath on referrerPath.id = Refs.referrer
            join ValidPaths as referencePath on referencePath.id = Refs.reference
          union all
          select 'DerivationOutputs', drvPath.path, DerivationOutputs.id, DerivationOutputs.path, '', '', '', '', ''
            from DerivationOutputs
            join ValidPaths as drvPath on drvPath.id = DerivationOutputs.drv
          union all
          select 'Realisations', drvPath, outputName, outputPath, signatures, '', '', '', ''
            from BuildTraceV3
          order by 1, 2, 3, 4, 5
        )SQL"};

    std::vector<std::string> rows;
    auto use = query.use();
    while (use.next()) {
        std::string row;
        for (int column = 0; column != 9; ++column) {
            if (column)
                row += '\x1f';
            row += use.getStr(column);
        }
        rows.push_back(std::move(row));
    }
    return rows;
}

void writeStoreFile(const TemporaryLocalStore & temporaryStore, const StorePath & path, std::string_view contents)
{
    std::ofstream out(temporaryStore.root / "nix/store" / std::string{path.to_string()}, std::ios::binary);
    out.write(contents.data(), contents.size());
    if (!out)
        throw SysError("writing test store object");
}

void expectEquivalentPathInfo(LocalStore & ordinary, LocalStore & batched, const StorePath & path)
{
    auto ordinaryInfo = ordinary.queryPathInfo(path);
    auto batchedInfo = batched.queryPathInfo(path);

    EXPECT_EQ(ordinaryInfo->path, batchedInfo->path);
    EXPECT_EQ(ordinaryInfo->narHash, batchedInfo->narHash);
    EXPECT_EQ(ordinaryInfo->references, batchedInfo->references);
    EXPECT_EQ(ordinaryInfo->registrationTime, batchedInfo->registrationTime);
    EXPECT_EQ(ordinaryInfo->narSize, batchedInfo->narSize);
    EXPECT_EQ(ordinaryInfo->ultimate, batchedInfo->ultimate);
    EXPECT_EQ(ordinaryInfo->sigs, batchedInfo->sigs);
    EXPECT_EQ(ordinaryInfo->ca, batchedInfo->ca);
}

TEST(LocalStoreRegistrationBatch, onePreparedPathGroupMatchesOrdinaryRegistration)
{
    TemporaryLocalStore ordinary;
    TemporaryLocalStore batched;

    auto dependency = ordinaryPathInfo(*ordinary.store, "batch-dependency");
    auto dependent = ordinaryPathInfo(*ordinary.store, "batch-dependent");
    dependent.references = {dependency.path};
    dependency.registrationTime = 1234;
    dependent.registrationTime = 5678;

    ValidPathInfos infos{
        {dependency.path, dependency},
        {dependent.path, dependent},
    };

    ordinary.store->registerValidPaths(infos);

    PreparedRegistrationCommand command = batched.store->preparePathRegistrationGroup(infos, 9999);
    batched.store->commitPreparedRegistrationCommands(std::span{&command, 1});

    expectEquivalentPathInfo(*ordinary.store, *batched.store, dependency.path);
    expectEquivalentPathInfo(*ordinary.store, *batched.store, dependent.path);
}

TEST(LocalStoreRegistrationBatch, severalPreparedCommandsMatchOrdinaryRegistrationAndSqliteRows)
{
    EnableExperimentalFeature caDerivations{"ca-derivations"};
    TemporaryLocalStore ordinary;
    TemporaryLocalStore batched;

    auto seed = ordinaryPathInfo(*ordinary.store, "batch-seed");
    seed.registrationTime = 1000;
    seed.narSize = 10;
    seed.sigs = {signature("path-original", 'o')};
    ordinary.store->registerValidPath(seed);
    batched.store->registerValidPath(seed);

    auto text = caPathInfo(
        *ordinary.store,
        "batch-text",
        TextInfo{
            .hash = hashString(HashAlgorithm::SHA256, "text contents"),
            .references = {seed.path},
        },
        2000);
    auto flat = caPathInfo(
        *ordinary.store,
        "batch-flat",
        FixedOutputInfo{
            .method = FileIngestionMethod::Flat,
            .hash = hashString(HashAlgorithm::SHA256, "flat contents"),
            .references = {},
        },
        3000);
    auto recursive = caPathInfo(
        *ordinary.store,
        "batch-recursive",
        FixedOutputInfo{
            .method = FileIngestionMethod::NixArchive,
            .hash = hashString(HashAlgorithm::SHA256, "recursive nar"),
            .references = {.others = {seed.path}},
        },
        4000);

    Derivation derivation{
        .name = "batch-derivation",
        .outputs = {{"out", {.output = DerivationOutput{DerivationOutput::Deferred{}}}}},
        .platform = "x86_64-linux",
        .builder = "/bin/sh",
        .env = {{"out", {.value = ""}}},
    };
    fillInOutputPaths(derivation, *ordinary.store);
    auto derivationContents = unparse(derivation, *ordinary.store);
    auto derivationHash = hashString(HashAlgorithm::SHA256, derivationContents);
    auto derivationInfo =
        caPathInfo(*ordinary.store, "batch-derivation.drv", TextInfo{.hash = derivationHash, .references = {}}, 5000);
    derivationInfo.narSize = derivationContents.size();
    writeStoreFile(ordinary, derivationInfo.path, derivationContents);
    writeStoreFile(batched, derivationInfo.path, derivationContents);

    ValidPathInfos infos{
        {text.path, text},
        {flat.path, flat},
        {recursive.path, recursive},
        {derivationInfo.path, derivationInfo},
    };

    ordinary.store->registerValidPaths(infos);
    auto outputMap = ordinary.store->queryStaticPartialDerivationOutputMap(derivationInfo.path);
    ASSERT_EQ(outputMap.size(), 1);
    ASSERT_TRUE(outputMap.at("out"));

    Realisation firstRealisation{
        UnkeyedRealisation{
            .outPath = *outputMap.at("out"),
            .signatures = {signature("realisation-first", 'a')},
        },
        DrvOutput{.drvPath = derivationInfo.path, .outputName = "out"},
    };
    auto secondRealisation = firstRealisation;
    secondRealisation.signatures = {signature("realisation-second", 'b')};
    ordinary.store->registerDrvOutputUnchecked(firstRealisation);
    ordinary.store->registerDrvOutputUnchecked(secondRealisation);
    auto seedReplacement = seed;
    seedReplacement.sigs = {signature("path-replacement", 'r')};
    ordinary.store->registerValidPath(seedReplacement);
    ordinary.store->addSignatures(seed.path, {signature("path-added", 'c')});

    PreparedRegistrationCommand commands[] = {
        batched.store->preparePathRegistrationGroup(infos, 9999),
        batched.store->prepareRealisationBatch(std::array{firstRealisation, secondRealisation}),
        batched.store->preparePathRegistrationGroup(ValidPathInfos{{seedReplacement.path, seedReplacement}}, 9999),
        batched.store->prepareAddSignatures(seed.path, {signature("path-added", 'c')}),
    };
    batched.store->commitPreparedRegistrationCommands(commands);

    for (const auto & [path, _] : infos)
        expectEquivalentPathInfo(*ordinary.store, *batched.store, path);
    expectEquivalentPathInfo(*ordinary.store, *batched.store, seed.path);
    EXPECT_EQ(
        ordinary.store->queryValidDerivers(*outputMap.at("out")),
        batched.store->queryValidDerivers(*outputMap.at("out")));
    EXPECT_EQ(
        ordinary.store->queryStaticPartialDerivationOutputMap(derivationInfo.path),
        batched.store->queryStaticPartialDerivationOutputMap(derivationInfo.path));
    EXPECT_EQ(
        *ordinary.store->queryRealisation(firstRealisation.id), *batched.store->queryRealisation(firstRealisation.id));
    EXPECT_EQ(registrationRows(*ordinary.store), registrationRows(*batched.store));

    std::filesystem::remove(batched.root / "nix/store" / std::string{derivationInfo.path.to_string()});
    auto preparedUpdate =
        batched.store->preparePathRegistrationGroup(ValidPathInfos{{derivationInfo.path, derivationInfo}}, 6000);
    ASSERT_EQ(preparedUpdate.paths.size(), 1);
    EXPECT_EQ(preparedUpdate.paths.front().disposition, PathRegistrationDisposition::Update);
    EXPECT_TRUE(preparedUpdate.paths.front().staticOutputs.empty());
}

TEST(LocalStoreRegistrationBatch, oversizedGroupAndLaterFailureRollBackTheCompleteCommandSpan)
{
    EnableExperimentalFeature caDerivations{"ca-derivations"};
    TemporaryLocalStore store;
    ValidPathInfos infos;
    for (size_t i = 0; i != 128; ++i) {
        auto info = ordinaryPathInfo(*store.store, fmt("oversized-%d", i));
        info.registrationTime = 7000 + i;
        infos.emplace(info.path, std::move(info));
    }

    auto group = store.store->preparePathRegistrationGroup(infos, 9999);
    ASSERT_GT(group.estimatedBytes, 4096);
    auto missingPath = StorePath::random("missing-signature-target");
    PreparedRegistrationCommand commands[] = {
        std::move(group),
        AddSignaturesCommand{
            .path = missingPath,
            .signatures = {signature("never-applied", 'z')},
        },
    };

    EXPECT_THROW(store.store->commitPreparedRegistrationCommands(commands), InvalidPath);
    for (const auto & [path, _] : infos)
        EXPECT_FALSE(store.store->isValidPath(path));
    EXPECT_TRUE(registrationRows(*store.store).empty());
}

TEST(LocalStoreRegistrationBatch, existingPathUpdateRetainsOrdinaryCaAcceptance)
{
    TemporaryLocalStore ordinary;
    TemporaryLocalStore batched;
    auto original = ordinaryPathInfo(*ordinary.store, "existing-ca-update");
    original.registrationTime = 8000;
    ordinary.store->registerValidPath(original);
    batched.store->registerValidPath(original);

    auto update = original;
    update.ca = ContentAddress{
        .method = ContentAddressMethod::Raw::Text,
        .hash = hashString(HashAlgorithm::SHA256, "not-the-path-hash"),
    };
    update.narSize = 12345;

    EXPECT_NO_THROW(ordinary.store->registerValidPath(update));
    auto command = PreparedRegistrationCommand{
        batched.store->preparePathRegistrationGroup(ValidPathInfos{{update.path, update}}, 9000)};
    EXPECT_NO_THROW(batched.store->commitPreparedRegistrationCommands(std::span{&command, 1}));
    expectEquivalentPathInfo(*ordinary.store, *batched.store, update.path);
}

TEST(LocalStoreRegistrationBatch, stalePreparedInsertRebasesAgainstTransactionCurrentPath)
{
    TemporaryLocalStore temporaryStore;
    auto first = temporaryStore.store;
    auto second = openStore(fmt("local?root=%s", temporaryStore.root.string())).cast<LocalStore>();

    auto incoming = ordinaryPathInfo(*first, "stale-prepared-insert");
    incoming.registrationTime = 9100;
    incoming.narSize = 20;
    incoming.references = {};
    auto command = PreparedRegistrationCommand{
        first->preparePathRegistrationGroup(ValidPathInfos{{incoming.path, incoming}}, 9999)};

    auto concurrent = incoming;
    concurrent.registrationTime = 9200;
    concurrent.narSize = 10;
    concurrent.ultimate = true;
    second->registerValidPath(concurrent);

    EXPECT_NO_THROW(first->commitPreparedRegistrationCommands(std::span{&command, 1}));
    auto info = first->queryPathInfo(incoming.path);
    EXPECT_EQ(info->registrationTime, 9200);
    EXPECT_EQ(info->narSize, 20);
    EXPECT_FALSE(info->ultimate);
}

} // namespace
} // namespace nix
