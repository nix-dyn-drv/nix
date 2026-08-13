#pragma once
///@file

#include <nlohmann/json.hpp>

#include "nix/util/types.hh"
#include "nix/store/path.hh"

namespace nix {

class Store;

namespace derivation {
template<typename Input, typename Out>
struct Derivation;
struct Output;
} // namespace derivation

using BasicDerivation = derivation::Derivation<StorePath, derivation::Output>;

/**
 * The `__json` structured attributes of a derivation.
 *
 * The DOM is LAZY: `parse()` may keep only the raw bytes and build the
 * `nlohmann` object on first access. That is why the object is private and every
 * reader goes through `dom()` — a direct read of an unbuilt DOM would look like
 * "this derivation has no structured attrs", which is a wrong build rather than
 * an error.
 *
 * Why bother: reading a derivation parsed `__json` eagerly, and rewriting its
 * placeholders round-tripped DOM -> dump -> rewrite -> parse -> DOM (the "TODO
 * rewrite the JSON AST properly" in `derivations.cc`). Profiled on a real llc
 * trampoline no-op, that was ~65-70% of a 13.3 s run — for derivations whose
 * attributes nothing ever looked at.
 *
 * #10760 makes the laziness matter MORE, not less. Once options live in the
 * derivation proper instead of being dug out of these attributes, the remaining
 * readers of a chunk derivation's multi-megabyte payload are rare, and a DOM
 * that is never built never costs anything. `elaborateLegacyOptions` is the one
 * place that still has to look, and it reaches the attributes through `dom()`
 * like every other reader.
 */
struct StructuredAttrs
{
    static constexpr std::string_view envVarName{"__json"};

private:
    /**
     * The DOM. Only valid when `materialized`; reach it via `dom()`.
     */
    mutable nlohmann::json::object_t domCache;

    /**
     * False when `rawEncoded` holds bytes that have not been parsed yet.
     */
    mutable bool materialized = true;

    /**
     * The raw `__json` bytes, kept so `unparse()` can return them verbatim and
     * the DOM can be built on demand. Dropped as soon as the DOM is mutated,
     * because stale bytes must never be handed back as the current value.
     */
    std::optional<std::string> rawEncoded;

    /**
     * Lazy index for `atTopLevel`: top-level key → byte range of its value in
     * `rawEncoded`. Built by ONE structural scan on the first probe; each
     * probe then parses only its own slice. Offsets stay valid across copies
     * (the copied string has identical content) and are only consulted while
     * `rawEncoded` is held, so DOM mutation (which drops the bytes) cannot
     * leave them dangling. `nullopt` = not built; empty map with `topIndexBad`
     * = the scan met something irregular and every probe must use `dom()`.
     */
    mutable std::optional<std::map<std::string, std::pair<size_t, size_t>, std::less<>>> topIndex;
    mutable bool topIndexBad = false;

public:
    StructuredAttrs() = default;

    /** Build directly from attributes that are already in hand (JSON drv format,
     *  the `derivation` primop). Nothing to defer in that case. */
    explicit StructuredAttrs(nlohmann::json::object_t dom)
        : domCache(std::move(dom))
    {
    }

    /**
     * Copying does NOT copy the DOM when the bytes are still held.
     *
     * `domCache` is a cache — it is `mutable` and `dom()` rebuilds it from
     * `rawEncoded` on demand — so a copy that carries the bytes has the same
     * value with a cold cache, and is free to leave it cold. Copying it instead
     * duplicates a `std::map` with a heap node per value, built from a blob that
     * is 0.6-35 MB on a chunked whole-graph derivation. That is strictly more
     * expensive than the memcpy of the bytes beside it, and on the hot path it is
     * pure waste: `resolve()` copies a derivation in order to REWRITE it, and the
     * rewrite invalidates the DOM immediately (and, since the `rawEncoded` guard
     * in `rewrite()`, never even consults it).
     *
     * Three call sites copy a whole `Derivation` and hence this: `mapInputs`,
     * `mapOutputs`, and `resolve()`'s `Basic result{...}`.
     *
     * When the bytes are GONE the DOM is the only representation left (it was
     * mutated), so it must be copied as before.
     *
     * The move operations are re-defaulted explicitly: declaring a copy
     * constructor suppresses the implicit ones, and silently turning every move
     * of this type into a copy would cost far more than this saves.
     */
    StructuredAttrs(const StructuredAttrs & other)
        : domCache(other.rawEncoded ? nlohmann::json::object_t{} : other.domCache)
        , materialized(other.rawEncoded ? false : other.materialized)
        , rawEncoded(other.rawEncoded)
    {
    }

    StructuredAttrs & operator=(const StructuredAttrs & other)
    {
        if (this != &other) {
            rawEncoded = other.rawEncoded;
            /* The index describes the PREVIOUS bytes; never let it survive an
               assignment (offsets into fresh content would be corruption, not
               staleness). Rebuilt on demand. */
            topIndex.reset();
            topIndexBad = false;
            if (rawEncoded) {
                domCache.clear();
                materialized = false;
            } else {
                domCache = other.domCache;
                materialized = other.materialized;
            }
        }
        return *this;
    }

    StructuredAttrs(StructuredAttrs &&) = default;
    StructuredAttrs & operator=(StructuredAttrs &&) = default;

    /**
     * The attributes, built from the raw bytes on first access.
     */
    const nlohmann::json::object_t & dom() const
    {
        if (!materialized) {
            domCache = nlohmann::json::parse(*rawEncoded).template get<nlohmann::json::object_t>();
            materialized = true;
        }
        return domCache;
    }

    /**
     * Mutable access. Drops the raw bytes: once the caller can change the DOM,
     * the bytes are no longer a faithful encoding of it.
     */
    nlohmann::json::object_t & dom()
    {
        (void) const_cast<const StructuredAttrs *>(this)->dom();
        rawEncoded.reset();
        return domCache;
    }

    /**
     * Probe ONE top-level attribute, without materializing the DOM when the
     * lever allows it (`NIX_PROTO_SAX=2`, default off).
     *
     * `elaborateLegacyOptions` answers ~14 top-level probes per legacy
     * derivation read — every one a scalar or small object — while the
     * payload beside them (a chunk derivation's file lists) is the bulk of
     * the document. `dom()` charges the whole document for the first probe:
     * profiled at 6.3% of the hermetic llc no-op, all of it materializing
     * values nothing on the scheduler side ever reads. This walks the RAW
     * bytes with a string/escape-aware balanced scan and parses only the
     * matched value's slice.
     *
     * Falls back to `dom()` whenever the DOM is already materialized (the
     * probe would be strictly slower than a map lookup), the lever is off,
     * or the scan meets anything irregular (escaped key, malformed input) —
     * correctness never depends on the scanner.
     */
    std::optional<nlohmann::json> atTopLevel(std::string_view name) const;

    /** Compare semantics, not representation: one side may still be raw bytes. */
    bool operator==(const StructuredAttrs & other) const
    {
        return dom() == other.dom();
    }

    /**
     * Parse from a JSON string. Used by `tryExtract`.
     */
    static StructuredAttrs parse(std::string_view encoded);

    /**
     * Same, taking ownership. `tryExtract` already owns the bytes it pulled out
     * of the env, so this avoids copying the whole `__json` blob once per
     * derivation read — which on a trampoline workload is every drv, every
     * resolution.
     */
    static StructuredAttrs parse(std::string && encoded);

    /**
     * Apply store-path rewrites. A rewrite is string substitution, so when the
     * DOM has not been built this is done on the raw bytes and no DOM is ever
     * built — which is what the `derivations.cc` TODO asked for.
     */
    void rewrite(const StringMap & rewrites);

    /**
     * Like `tryParse`, but removes the env var which encoded the structured
     * attrs from the map if one is found.
     */
    static std::optional<StructuredAttrs> tryExtract(StringPairs & env);

    /**
     * Opposite of `tryParse`, at least if one makes a map from this
     * single key-value PR.
     */
    std::pair<std::string_view, std::string> unparse() const;

    /**
     * Ensures that the structured attrs "env var" is not in used, so we
     * are free to use it instead.
     */
    static void checkKeyNotInUse(const StringPairs & env);

    nlohmann::json::object_t prepareStructuredAttrs(
        Store & store,
        const BasicDerivation & drv,
        const StorePathSet & inputPaths,
        const StringSet & outputNames) const;

    /**
     * As a convenience to bash scripts, write a shell file that
     * maps all attributes that are representable in bash -
     * namely, strings, integers, nulls, Booleans, and arrays and
     * objects consisting entirely of those values. (So nested
     * arrays or objects are not supported.)
     *
     * @param prepared This should be the result of
     * `prepareStructuredAttrs`, *not* the original `structuredAttrs`
     * field.
     */
    static std::string writeShell(const nlohmann::json::object_t & prepared);
};

} // namespace nix
