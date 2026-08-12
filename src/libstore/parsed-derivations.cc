#include "nix/store/parsed-derivations.hh"
#include "nix/util/environment-variables.hh"
#include "nix/store/store-api.hh"
#include "nix/store/derivations.hh"
#include "nix/store/derivation-options.hh"

#include <nlohmann/json.hpp>
#include <regex>

namespace nix {

/* Defer building the `__json` DOM until something reads it.
 *
 * `NIX_PROTO_SAX=0` restores the eager parse, kept as an A/B switch while this is
 * measured; there is no correctness difference, only WHEN the parse happens (and
 * therefore when a malformed `__json` is reported).
 *
 * Earlier iterations of this used a substring scan over the raw bytes to decide
 * whether skipping was safe, because callers read the DOM field directly. That
 * scan then cost ~49% of the run it was meant to speed up — 25 `find()` passes
 * per blob, every one a full scan on the common miss. Making the DOM private and
 * lazy removes the need to guess: nothing can observe an unbuilt DOM, so no hint
 * is required and no bytes are scanned. */
static bool lazyStructuredAttrs()
{
    static const bool e = getEnv("NIX_PROTO_SAX").value_or("1") != "0";
    return e;
}

StructuredAttrs StructuredAttrs::parse(std::string_view encoded)
{
    try {
        StructuredAttrs r;
        if (lazyStructuredAttrs()) {
            r.rawEncoded = std::string(encoded);
            r.materialized = false;
        } else {
            r.domCache = nlohmann::json::parse(encoded);
            r.materialized = true;
        }
        return r;
    } catch (std::exception & e) {
        throw Error("cannot process %s attribute: %s", envVarName, e.what());
    }
}

StructuredAttrs StructuredAttrs::parse(std::string && encoded)
{
    try {
        StructuredAttrs r;
        if (lazyStructuredAttrs()) {
            /* The point of the overload: keep the caller's buffer instead of
               copying a blob that can be megabytes on a generated per-edge
               derivation. */
            r.rawEncoded = std::move(encoded);
            r.materialized = false;
        } else {
            r.domCache = nlohmann::json::parse(encoded);
            r.materialized = true;
        }
        return r;
    } catch (std::exception & e) {
        throw Error("cannot process %s attribute: %s", envVarName, e.what());
    }
}

void StructuredAttrs::rewrite(const StringMap & rewrites)
{
    /* The whole point of keeping the bytes: a rewrite is string substitution, so
       whenever the bytes are still around there is nothing to dump and nothing to
       re-parse. This is the `derivations.cc` "rewrite the JSON AST properly,
       rather than dump parse round trip" TODO, answered by not having to use the
       AST.

       The test is `rawEncoded`, NOT `!materialized`. Per the invariant on that
       member, the bytes are dropped as soon as the DOM is MUTATED, so their mere
       presence already means they faithfully encode the current value — a
       read-only `dom()` materializes the cache but deliberately keeps them. That
       distinction is the whole ballgame here: `DerivationOptions` reads the DOM
       through eight read-only `dom()` calls before a derivation is resolved, so
       under the old `!materialized` test every subsequent rewrite dumped and
       re-parsed a multi-MB blob whose correct bytes were sitting right there.
       Measured in the Chromium dispatch tail: nlohmann serializer+lexer frames
       were 2.11% of parent CPU, against a rewrite chain that this same series of
       fixes has since cut by ~5.6x — so that share was about to become the
       visible one.

       The DOM, if a read built one, is stale once the bytes change: drop it and
       let the next reader rebuild lazily from the rewritten bytes. Callers cannot
       hold a `dom()` reference across this call, but that was already true — the
       round-trip below reassigns `domCache` outright. */
    if (rawEncoded) {
        rawEncoded = rewriteStrings(std::move(*rawEncoded), rewrites);
        materialized = false;
        domCache.clear();
        return;
    }
    /* Reached only when the DOM was MUTATED and the bytes are therefore gone
       (e.g. `prepareStructuredAttrs`). Genuinely needs the round-trip. */
    auto jsonS = static_cast<nlohmann::json>(domCache).dump();
    jsonS = rewriteStrings(std::move(jsonS), rewrites);
    domCache = nlohmann::json::parse(jsonS);
    materialized = true;
    rawEncoded.reset();
}

std::optional<StructuredAttrs> StructuredAttrs::tryExtract(StringPairs & env)
{
    /* Parse the __json attribute, if any. */
    auto jsonAttr = env.find(envVarName);
    if (jsonAttr != env.end()) {
        auto encoded = std::move(jsonAttr->second);
        env.erase(jsonAttr);
        /* std::move: these bytes are ours already, and copying them here was one
           full blob copy per derivation read. */
        return parse(std::move(encoded));
    } else
        return {};
}

std::pair<std::string_view, std::string> StructuredAttrs::unparse() const
{
    /* If we still hold the bytes, they ARE the value — returning them skips a
       serialization. `dom()` is deliberately not called here.

       Testing `rawEncoded` rather than `!materialized` for the same reason as in
       `rewrite()` above: the bytes are dropped when the DOM is MUTATED, so their
       presence alone means they are current. A read-only `dom()` leaves them
       intact, and under the old test that read cost every later `unparse()` a
       full re-serialization of a blob it already had verbatim. */
    if (rawEncoded)
        return {envVarName, *rawEncoded};
    // TODO don't copy the JSON object just to dump it.
    return {envVarName, static_cast<nlohmann::json>(domCache).dump()};
}

void StructuredAttrs::checkKeyNotInUse(const StringPairs & env)
{
    if (env.count(envVarName))
        throw Error(
            "Cannot have an environment variable named '__json'. This key is reserved for encoding structured attrs");
}

static std::regex shVarName("[A-Za-z_][A-Za-z0-9_]*");

/**
 * Write a JSON representation of store object metadata, such as the
 * hash and the references.
 *
 * @note Do *not* use `ValidPathInfo::toJSON` because this function is
 * subject to stronger stability requirements since it is used to
 * prepare build environments. Perhaps someday we'll have a versionining
 * mechanism to allow this to evolve again and get back in sync, but for
 * now we must not change - not even extend - the behavior.
 */
static nlohmann::json pathInfoToJSON(Store & store, const StorePathSet & storePaths)
{
    using nlohmann::json;

    nlohmann::json::array_t jsonList = json::array();

    for (auto & storePath : storePaths) {
        auto info = store.queryPathInfo(storePath);

        auto & jsonPath = jsonList.emplace_back(json::object());

        jsonPath["narHash"] = info->narHash.to_string(HashFormat::Nix32, true);
        jsonPath["narSize"] = info->narSize;

        {
            auto & jsonRefs = jsonPath["references"] = json::array();
            for (auto & ref : info->references)
                jsonRefs.emplace_back(store.printStorePath(ref));
        }

        if (info->ca)
            jsonPath["ca"] = renderContentAddress(info->ca);

        // Add the path to the object whose metadata we are including.
        jsonPath["path"] = store.printStorePath(storePath);

        jsonPath["valid"] = true;

        jsonPath["closureSize"] = ({
            uint64_t totalNarSize = 0;
            StorePathSet closure;
            store.computeFSClosure(info->path, closure, false, false);
            for (auto & p : closure) {
                auto info = store.queryPathInfo(p);
                totalNarSize += info->narSize;
            }
            totalNarSize;
        });
    }
    return jsonList;
}

nlohmann::json::object_t StructuredAttrs::prepareStructuredAttrs(
    Store & store,
    const DerivationOptions<StorePath> & drvOptions,
    const StorePathSet & inputPaths,
    const std::map<std::string, derivation::Output> & outputs) const
{
    /* Copy to then modify */
    auto json = dom(); /* materializes: the builder must get the real attrs */

    /* Add an "outputs" object containing the output paths. */
    nlohmann::json outputsJson;
    for (auto & i : outputs)
        outputsJson[i.first] = hashPlaceholder(i.first);
    json["outputs"] = std::move(outputsJson);

    /* Handle exportReferencesGraph. */
    for (auto & [key, storePaths] : drvOptions.exportReferencesGraph) {
        json[key] = pathInfoToJSON(store, store.exportReferences(storePaths, inputPaths));
    }

    return json;
}

std::string StructuredAttrs::writeShell(const nlohmann::json::object_t & json)
{

    auto handleSimpleType = [](const nlohmann::json & value) -> std::optional<std::string> {
        if (value.is_string())
            return escapeShellArgAlways(value.get<std::string_view>());

        if (value.is_number()) {
            auto f = value.get<float>();
            if (std::ceil(f) == f)
                return std::to_string(value.get<int>());
        }

        if (value.is_null())
            return std::string("''");

        if (value.is_boolean())
            return value.get<bool>() ? std::string("1") : std::string("");

        return {};
    };

    std::string jsonSh;

    for (auto & [key, value] : json) {

        if (!std::regex_match(key, shVarName))
            continue;

        auto s = handleSimpleType(value);
        if (s)
            jsonSh += fmt("declare %s=%s\n", key, *s);

        else if (value.is_array()) {
            std::string s2;
            bool good = true;

            for (auto & value2 : value) {
                auto s3 = handleSimpleType(value2);
                if (!s3) {
                    good = false;
                    break;
                }
                s2 += *s3;
                s2 += ' ';
            }

            if (good)
                jsonSh += fmt("declare -a %s=(%s)\n", key, s2);
        }

        else if (value.is_object()) {
            std::string s2;
            bool good = true;

            for (auto & [key2, value2] : value.items()) {
                auto s3 = handleSimpleType(value2);
                if (!s3) {
                    good = false;
                    break;
                }
                s2 += fmt("[%s]=%s ", escapeShellArgAlways(key2), *s3);
            }

            if (good)
                jsonSh += fmt("declare -A %s=(%s)\n", key, s2);
        }
    }

    return jsonSh;
}

} // namespace nix
