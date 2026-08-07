# Daemon-wide write-back path registration broker

**Date:** 2026-08-05
**Status:** Design for review
**Target branch:** `slim-on-master`

## 1. Summary

Add experimental `LocalStore` and `LocalOverlayStore` variants whose path metadata registration is acknowledged after it has been accepted into a daemon-wide in-memory cache, rather than after SQLite commits it.

The cache is owned by a dedicated broker process supervised by `nix daemon`. Every forked daemon worker uses the same broker. The broker provides cross-worker visibility of accepted metadata and is the only process that performs ordinary metadata writes to the store database. A single background writer coalesces accepted registration groups into large SQLite transactions.

The resulting registration lifecycle is:

```text
absent -> accepted in broker memory -> durable in SQLite
```

A successful call to `registerValidPaths()` means **accepted**, not necessarily **durable**. Accepted metadata is immediately visible to every broker-aware daemon worker. It may be lost if the broker, daemon, or machine crashes before the corresponding SQLite transaction commits. This loss is intentional: the feature is a build-throughput optimisation, and an affected build can be run again.

Within a running daemon, accepted metadata must remain consistent and usable:

- a second daemon worker must see an accepted path as valid;
- its complete `ValidPathInfo` and pending references must be queryable;
- garbage collection must not delete an accepted path;
- related paths submitted by one registration call must be committed atomically;
- realisations must not become durable before their output paths;
- direct non-broker-aware access to the same local database must be rejected while broker mode is active.

The user-visible store URI schemes are:

```text
local-writeback
local-overlay-writeback
```

Both are gated by a new experimental feature named `write-back-store`.

## 2. Motivation and current behaviour

`LocalStore::registerValidPaths()` currently performs all validation and registration synchronously in one SQLite transaction. The caller waits for the transaction, including SQLite lock acquisition and commit. Multiple daemon clients do not share one `LocalStore`: socket-mode `nix daemon` forks a worker per accepted connection, and each worker opens its own store and SQLite connection. Concurrent builds therefore produce concurrent SQLite writers.

`LocalOverlayStore` amplifies the problem. `isValidPathUncached()` recursively copies lower-store path metadata into the upper database and calls `LocalStore::registerValidPath()` once for each path in the closure. Each call can become a separate transaction. `registerValidPaths()` also performs a lower-layer metadata registration followed by the caller's registration, again synchronously.

The existing process-local path-info cache does not solve this:

- it is disabled in daemon workers by `runDaemon()`;
- it does not make pending registrations visible to other worker processes;
- it does not reduce the number of SQLite writers;
- it cannot safely let output path locks go before other workers can observe validity.

The goal is not merely to batch calls made by one worker. The goal is to remove SQLite commit latency from the normal registration critical path and funnel writes from all daemon workers through one coalescing writer.

## 3. Goals

### 3.1 Functional goals

1. `registerValidPaths()` returns after daemon-wide in-memory acceptance, without waiting for SQLite.
2. Accepted registrations are visible to all broker-aware daemon workers before durability.
3. One SQLite writer commits all normal buffered metadata mutations.
4. Every `registerValidPaths()` call is an atomic registration group and is never split across transactions.
5. A transaction may contain multiple complete groups.
6. Reference dependencies are always durable in the same transaction, durable in an earlier transaction, or accepted in an earlier group.
7. `LocalOverlayStore` lower-layer closure copy-up is accepted as one group rather than one transaction per path.
8. Repeated registrations preserve the sequential semantics of the current `LocalStore` implementation.
9. Realisations and signature changes remain coherent with pending path registrations.
10. Garbage collection and destructive maintenance cannot race with pending metadata.
11. A broker crash may lose accepted but non-durable metadata without corrupting SQLite.
12. The implementation exposes enough metrics and test controls to measure batching and validate failure behaviour.

### 3.2 Performance goals

1. No SQLite write occurs on the caller's normal `registerValidPaths()` path.
2. A burst of registrations from many daemon workers is reduced to a small number of SQLite transactions.
3. Validation and IPC admission may execute concurrently; durable SQLite writes remain single-threaded.
4. The SQLite transaction contains no avoidable filesystem parsing or graph validation. Expensive preparation happens before acceptance.
5. Pending metadata queries do not require the writer connection.
6. Memory use is bounded; prolonged database failure causes backpressure rather than unbounded queue growth.

### 3.3 Success criteria

The first implementation is acceptable when all of the following hold:

- while the writer is paused before commit, a registration call returns and a different daemon worker can query the path and its references;
- while another connection deliberately holds SQLite's write lock, broker admission still returns before that lock is released, subject only to the configured pending-memory bound;
- a pending path cannot be collected;
- killing the broker before commit leaves SQLite transactionally valid, and restarting the daemon treats the lost path as unregistered;
- lower-layer closure copy-up produces one accepted group and no per-path SQLite transactions;
- a synthetic 32-client registration burst reduces SQLite transaction count by at least 90% relative to ordinary `LocalStore`;
- the complete existing local-store and local-overlay-store test suites continue to pass for their original schemes;
- differential tests show that the final durable database state matches sequential ordinary `LocalStore` for the same ordered mutations;
- a long-lived `RemoteStore` clears volatile positive metadata when it reconnects to a new broker epoch.

## 4. Non-goals

The first version does not provide:

- crash recovery for the in-memory queue;
- an on-disk journal outside SQLite;
- compatibility with arbitrary direct `local` access while the broker is active;
- changes to the existing SQLite schema; the pending queue and indexes are memory-only;
- a distributed broker across machines;
- more than one active broker for one state directory;
- Windows support;
- asynchronous NAR writes or asynchronous store-object filesystem creation;
- same-epoch push invalidation of ordinary Nix client path-info caches;
- general-purpose asynchronous execution of every local-store mutation.

A future persistent journal could strengthen durability, but it would change the optimisation's cost model and is deliberately excluded.

## 5. User-visible interface

### 5.1 Store variants

Add two separate store configurations rather than changing existing store semantics:

```text
local-writeback://...
local-overlay-writeback://...
```

C++ names:

```text
WriteBackLocalStoreConfig
WriteBackLocalStore
WriteBackLocalOverlayStoreConfig
WriteBackLocalOverlayStore
```

The overlay variant inherits the existing overlay settings, including `lower-store`, `upper-layer`, `check-mount`, and `remount-hook`.

These schemes require a broker endpoint injected by `nix daemon`. Opening them directly without such an endpoint fails with a message stating that the store must be used through a daemon configured for the same write-back scheme. `nix daemon --stdio` is supported by starting the same child broker before opening the stdio store.

### 5.2 Initial tuning settings

The following settings are performance controls, not correctness controls:

| Setting | Initial default | Meaning |
|---|---:|---|
| `registration-reader-connections` | `8` | Maximum concurrent broker SQLite readers used during admission |
| `registration-flush-delay` | `100 ms` | Maximum idle coalescing delay after the first pending group |
| `registration-flush-paths` | `2048` | Start a flush immediately when this many path operations are pending |
| `registration-flush-bytes` | `16 MiB` | Start a flush immediately at this estimated pending payload size |
| `registration-transaction-paths` | `16384` | Soft maximum path operations selected for one transaction |
| `registration-transaction-bytes` | `64 MiB` | Soft maximum prepared payload selected for one transaction |
| `registration-max-pending-bytes` | `256 MiB` | Hard queue bound; admissions block above this limit |
| `registration-retry-max-delay` | `1 s` | Maximum delay between retries of a transient SQLite busy/locked error |

A single registration group is never split to satisfy a soft transaction limit. An oversized group is committed alone.

These defaults are intentionally conservative. Benchmarks may change them without changing the architecture or consistency contract.

## 6. Consistency model

### 6.1 States and linearization points

Each accepted command receives a monotonically increasing 64-bit sequence number within a random broker epoch.

```text
submitted -> validated -> accepted(sequence) -> durable(sequence)
```

The linearization points are:

- **Acceptance:** the complete command is inserted into all broker indexes while holding the broker state mutex. The acknowledgement is sent only afterward.
- **Durability:** the SQLite transaction containing the command commits.

After the acceptance acknowledgement, every broker-aware worker must observe the accepted state. There is no promise that a non-broker-aware process can observe it.

The broker publishes:

```text
lastAcceptedSequence
lastDurableSequence
brokerEpoch
```

A durability barrier for sequence `S` completes when `lastDurableSequence >= S`.

### 6.2 Crash semantics

If the daemon or broker exits before a command becomes durable:

- SQLite remains in its previous transactionally consistent state;
- the accepted command is lost;
- store objects already written to the filesystem may remain as unregistered garbage;
- a later build may rebuild or re-register them.

No acknowledgement is retroactively converted into an error. This is the explicit durability trade-off of the feature.

### 6.3 Reference ordering

A path registration stage may reference only paths that are:

1. durable in SQLite;
2. already accepted at a lower sequence number;
3. included in the same stage; or
4. included in an earlier stage of the same registration group.

References to a future group or a later stage are rejected. This ordering makes every sequence prefix dependency-closed and lets the durable writer apply stages in order. The writer can therefore commit any complete prefix without constructing a new cross-group topological order.

Cycles wholly inside one registration group are rejected before acceptance. A cycle cannot be introduced across groups because later paths cannot be referenced by earlier accepted groups.

### 6.4 Group atomicity

One call to `registerValidPaths()` maps to one `PathRegistrationGroup`. For the overlay variant, lower-layer copy-up operations and the caller's operations are stages of that same group.

The writer never splits a group between transactions. If a transaction fails, no part of any group in it becomes durable.

### 6.5 Sequential mutation semantics

The broker globally orders commands by acceptance sequence. The durable writer applies commands in that order. Repeated operations on the same path must produce the same final state as calling the current ordinary `LocalStore` methods sequentially in that order.

For `registerValidPaths()` this means:

- a new path gets its registration time and deriver from its first insertion;
- `registrationTime == 0` is normalised once, at broker acceptance time;
- a later registration of an existing path updates `narSize`, `narHash`, `ultimate`, `sigs`, and `ca` as `updatePathInfo()` does;
- a later registration does not change the existing path's registration time or deriver;
- references accumulate because the current SQL path only inserts references and does not remove old ones;
- derivation output mappings are generated on the first insertion of a derivation path, not on later metadata updates;
- `registerValidPaths()` replacement semantics for `sigs` remain distinct from `addSignatures()` union semantics.

The in-memory effective view follows these rules before SQLite catches up.

## 7. Architecture

```text
                              supervised child
                         +-------------------------+
                         | Registration broker     |
                         |                         |
 daemon worker A --------| IPC admission/query    |
 daemon worker B --------| IPC admission/query    |
 daemon worker C --------| IPC admission/query    |
                         |          |              |
                         | pending indexes         |
                         |          |              |
                         | one flusher thread      |
                         +----------|--------------+
                                    |
                                    | one write connection
                                    v
                              SQLite store DB

 daemon workers retain local SQLite connections for durable reads only.
```

The implementation consists of five pieces:

1. daemon supervision and runtime endpoint injection;
2. broker IPC server;
3. broker in-memory state and indexes;
4. one durable writer;
5. write-back local-store variants and their broker client.

## 8. Daemon lifecycle and supervision

### 8.1 Startup

`runDaemon()` detects a common `WriteBackStoreConfig` interface implemented by both write-back configurations.

Before accepting a client connection it:

1. creates the database directory if needed, opens `<state-dir>/db/write-back-mode.lock`, and acquires the exclusive broker-mode `flock`;
2. creates a private runtime endpoint description and control socket pair;
3. forks a broker child, leaving the parent and broker with references to the same locked open file description;
4. waits on a readiness pipe;
5. receives the broker epoch and random authentication cookie;
6. injects the endpoint into the already parsed store config;
7. begins accepting daemon clients only after broker readiness.

The broker child:

1. installs parent-death and control-channel handling so it exits if the daemon supervisor disappears;
2. opens a plain durable `LocalStore` using the `LocalStoreConfig` base of the write-back config and the internal `BrokerWriter` access role;
3. completes the ordinary pre-existing `LocalStore` schema initialization while the inherited broker-mode lock excludes ordinary access;
4. creates `<state-dir>/registration-broker` with mode `0700`;
5. binds `<state-dir>/registration-broker/socket` with mode `0600`;
6. starts its acceptor and flusher threads;
7. reports readiness.

This feature adds no SQLite tables or schema migration. Any migration already required by the checked-out `LocalStore` schema is completed by the broker writer before daemon workers are admitted.

For `local-overlay-writeback`, the broker still opens a plain `LocalStore` over the same store and state directories. Overlay-specific lower-store expansion happens before broker acceptance; the durable writer only needs to update the upper database.

### 8.2 Worker creation

The existing Unix-socket daemon model remains one forked worker per client connection. Each such worker closes its inherited broker-mode lock descriptor, opens the configured write-back store, and creates a `PathRegistrationBrokerClient` from the injected endpoint. The daemon parent retains its descriptor until every worker has been stopped; therefore broker death cannot create a window in which ordinary direct access starts while old workers are still alive. In `--stdio` mode the single process is both supervisor and request processor, so it retains the mode-lock descriptor while opening its `BrokerClient` store.

The client connects lazily and maintains a bounded connection pool so concurrent build threads in one daemon worker can issue broker calls concurrently. Each leased connection has one synchronous request/response in flight; no client-side response thread is required.

### 8.3 Supervision failure policy

The daemon parent distinguishes the broker PID from ordinary worker PIDs.

An unexpected broker exit is fatal to the daemon instance. The parent:

1. stops accepting new clients;
2. sends termination to tracked daemon workers;
3. exits non-zero so the service manager can restart the complete daemon and broker epoch.

The first version does not restart only the broker while old workers continue. Continuing would require reconciling worker-local assumptions with a new empty pending cache and is unnecessary because accepted metadata is explicitly crash-discardable.

### 8.4 Normal shutdown

On an orderly daemon shutdown, the parent stops accepting clients and asks the broker to quiesce:

1. reject new admissions;
2. allow tracked workers to finish or terminate them according to the normal shutdown policy;
3. finish or retry the current transaction;
4. flush all accepted commands;
5. close broker client connections and remove the socket;
6. wait for the broker and all daemon workers to exit;
7. release the parent's broker-mode lock descriptor;
8. exit.

Forced termination may skip the flush and follows the documented crash semantics. The parent deliberately retains the mode lock throughout worker termination.

## 9. Exclusive broker mode

Pending metadata is invisible to ordinary `LocalStore`, so mixed direct access would be unsafe. The implementation enforces, rather than merely documents, that only broker-aware clients access the database while the broker is active.

Add `<state-dir>/db/write-back-mode.lock` with four internal database access roles:

```text
Ordinary
BrokerClient
BrokerReader
BrokerWriter
```

- An ordinary `LocalStore`, including a read-only one, acquires a shared lock for its lifetime.
- The daemon supervisor acquires the exclusive lock before forking the broker. The supervisor and broker retain the inherited locked open file description for the lifetime of the daemon epoch.
- `BrokerReader` connections are read-only and `BrokerWriter` is the sole normal write-capable connection. Both internal roles prove that the supervisor already holds the exclusive mode lock.
- A broker-aware daemon worker is allowed to open its durable connection without acquiring the ordinary shared lock; this role can only be injected by the supervising daemon, not selected through a public URI parameter. Its SQLite connection runs with `PRAGMA query_only = ON` outside an authenticated maintenance scope, so an unaudited direct write fails closed.

Consequences:

- broker startup fails if an ordinary local store is already open;
- an ordinary local store open fails immediately while broker mode is active;
- two brokers cannot run against the same state directory;
- the broker is the only normal SQLite writer.

The existing schema `big-lock` and `gc.lock` retain their current purposes; the new lock only excludes broker-unaware database access.

## 10. Broker command model

Every accepted mutation is an immutable `RegistrationCommand` with one sequence number and an estimated memory cost.

```cpp
using RegistrationCommand = std::variant<
    PathRegistrationGroup,
    RealisationRegistrationBatch,
    AddSignaturesCommand>;
```

Destructive or uncommon mutations use the maintenance protocol instead of entering this asynchronous stream. Every existing `LocalStore` SQLite mutation must be classified as brokered, maintenance-scoped, or broker-startup-only; there is no unclassified write path in a `BrokerClient` store.

### 10.1 Path registration group

A path group contains one or more ordered stages:

```cpp
struct PathRegistrationGroup {
    std::vector<PathRegistrationStage> stages;
};

struct PathRegistrationStage {
    ValidPathInfos infos; // one entry per path in this stage
    PreparedDerivationOutputs derivationOutputs;
};
```

Stages are needed because overlay registration can intentionally operate on one path twice:

1. register metadata copied from the lower store;
2. apply the caller's metadata update.

Collapsing those into one map would not preserve current sequential merge behaviour.

A plain `local-writeback` call normally has one stage. An overlay call has a lower-copy stage when needed, followed by the original stage.

### 10.2 Realisation registration batch

A realisation batch is an ordered vector. The overlay variant places a lower-layer realisation first and the caller's realisation second when both exist.

The broker applies the current compatibility rule before acceptance:

- compatible realisations merge signatures;
- an incompatible existing or pending realisation rejects the call synchronously.

Each realisation records the accepted sequence on which its output path depends. The broker accepts it only when the output path is durable or accepted, and the writer cannot apply it before that path-registration sequence.

### 10.3 Add signatures

`addSignatures(path, sigs)` is routed to the broker rather than forcing a durability barrier. It unions signatures into the effective pending path state and is applied in global sequence order.

The broker rejects the operation unless the path is durable or accepted.

### 10.4 Operations using maintenance mode

The following operations drain the queue and acquire an exclusive broker maintenance lease before calling the existing durable implementation:

- garbage collection and explicit deletion;
- every `verifyStore()` invocation, because verification can invalidate paths or fill missing database fields even without repair mode;
- database vacuuming;
- build-trace deletion.

Pure read queries continue to use broker-aware query methods without a maintenance lease.

## 11. Preparation and validation

SQLite transactions contain only database work. Refactor registration preparation out of `LocalStore::addValidPath()` and `LocalStore::registerValidPaths()` into a reusable prepared representation.

The broker must preserve a subtle existing distinction: inserting a new path runs content-address and derivation validation in `addValidPath()`, while updating an existing path through `updatePathInfo()` does not. Concurrent acceptance or commit must not make the result depend on a stale new-versus-existing observation. Admission therefore uses an optimistic loop:

1. perform protocol, collection-size, and SHA-256 checks;
2. reserve admission and acquire shared GC protection when required;
3. under the broker state mutex, record `lastDurableSequence` and snapshot relevant pending entries;
4. outside the state mutex, borrow a read-only database connection, query durable base paths and unresolved references, parse derivations, compute derivation output maps, check same-group cycles, and compute new-path content-address and invariant results without publishing state;
5. reacquire the state mutex; if `lastDurableSequence` changed, release it and repeat every durable base or dependency read that is not still represented by a pending entry. The first implementation may conservatively repeat the complete durable read set. This handles both newly inserted rows and updates that committed and were evicted while preparation ran;
6. re-read current pending entries and apply every stage to the latest effective base in acceptance order;
7. raise a new-path-only validation error only if the path is still new at this final check. If an earlier concurrent command made it an update, ignore that new-only result, matching ordinary `LocalStore`;
8. check stage ordering, reference existence, repeated-path merge semantics, realisation compatibility, and output-path prerequisites against the final effective view;
9. normalise `registrationTime == 0` for paths that are still new;
10. assign one sequence, append the immutable command, publish all indexes, and acknowledge only after publication.

The maintenance gate prevents deletion and other non-monotonic database changes while an admission reservation exists. A concurrent broker commit is handled by the durable-watermark retry; a concurrent admission is handled by re-reading pending state at the final mutex acquisition. The path files and derivations already reside in the shared store filesystem, so preparation needs no NAR transfer. Prepared derivation output mappings are carried into the durable command, and the writer performs no derivation parsing while holding a SQLite transaction.

Connection-handler threads perform preparation and durable reads concurrently through the bounded reader pool. Only final canonical merge, reference validation, sequence assignment, and index publication are serialized under the broker state mutex.

## 12. Broker in-memory state

The broker stores an ordered command queue plus materialized indexes for queries.

### 12.1 Core queue state

```text
brokerEpoch
lastAcceptedSequence
lastDurableSequence
ordered deque<RegistrationCommand>
current flush prefix, if any
estimated pending bytes
maintenance state
active admission reservations
gc-lock state
fatal error, if any
```

Commands being flushed remain visible in the pending indexes until after SQLite commits and the durable watermark advances.

### 12.2 Path index

```text
StorePath -> PendingPathEntry
```

A pending path entry contains:

- effective `ValidPathInfo` after all accepted operations;
- whether the path existed durably before its first pending operation;
- first and latest touching sequence;
- sequences of uncommitted operations touching it;
- prepared derivation output mappings for a new derivation path.

When the first pending operation targets an already durable path, the broker reads its durable path info and applies pending updates to that base. The first version does not retain a separate durable metadata cache after the pending entry is evicted: the broker's own flusher changes durable rows, and cache invalidation would otherwise become another ordering mechanism. The bounded read pool and SQLite WAL make repeated durable reads preferable to a second coherence protocol.

### 12.3 Secondary indexes

The broker maintains:

```text
reference path -> pending referrer paths
output path -> pending valid derivation paths
derivation path -> pending static output map
hash part -> pending store path candidates
DrvOutput -> effective pending realisation
```

Each secondary-index edge records the latest uncommitted sequence that requires it. After a prefix commits, an edge is removed only when no later pending command still requires it.

References only accumulate through asynchronous path registration, so query combination is a set union with durable SQLite state.

### 12.4 Cleanup after commit

The writer does not hold the broker state mutex during SQLite work.

It:

1. marks a complete sequence prefix as flushing;
2. copies immutable prepared commands;
3. releases the state mutex;
4. commits the SQLite transaction;
5. reacquires the state mutex;
6. advances `lastDurableSequence`;
7. removes committed queue entries;
8. removes path and secondary-index entries that have no later pending command;
9. wakes barriers and blocked producers.

Registrations accepted during the SQLite transaction receive higher sequence numbers and remain for the next prefix. If they touch a path in the flushing prefix, its effective pending entry remains until the later command is also durable.

## 13. Read behaviour

A write-back store composes the broker's accepted overlay with its local durable SQLite view. The daemon continues to set the ordinary path-info cache size to zero. The first version adds no process-local negative cache, because cross-worker acceptance would invalidate it.

### 13.1 `isValidPathUncached`

Validity can use the fast durable-first order because a pending update cannot make a durable path invalid:

```text
SQLite valid -> true
broker pending valid -> true
SQLite recheck valid -> true
otherwise false
```

The final SQLite recheck closes the race in which a pending entry commits and is evicted between the first SQLite miss and the broker query. For the overlay variant, a lower-store check follows the second SQLite miss. A lower hit triggers one closure-copy registration group and returns after broker acceptance.

`queryValidPaths()` applies the same rule in bulk: query SQLite for the requested set, send one broker validity request for durable misses, then recheck only paths that missed both sources. It must not issue one IPC round trip per path.

### 13.2 `queryPathInfoUncached`

Pending updates may override durable fields, so the broker must be checked first:

```text
broker effective pending info -> return it
SQLite durable info -> return it
overlay lower store -> return it
otherwise missing
```

The broker returns a complete effective `ValidPathInfo`, including durable references plus pending additions when the path already exists in SQLite.

### 13.3 `queryAllValidPaths`

To avoid a commit/eviction gap:

1. take a broker pending-path snapshot under the broker mutex;
2. query all durable SQLite paths;
3. return the union.

A path pending at the broker snapshot remains in that snapshot even if it commits before the SQLite query. A path accepted after the snapshot is outside the operation's linearization point and need not be included.

### 13.4 `queryReferrers` and `queryGCReferrers`

Take a broker snapshot of pending referrer additions, query SQLite, and union the sets.

`WriteBackLocalOverlayStore::queryReferrers()` also unions lower-store referrers, preserving existing overlay semantics. `queryGCReferrers()` intentionally excludes lower-layer-only referrers, as the current overlay store does, but includes accepted upper-layer referrers.

### 13.5 Derivation queries

`queryValidDerivers()` and static derivation output queries combine broker prepared mappings with SQLite results. Pending mappings take precedence for an exact `(drv, outputName)` key; set-valued results are unions.

This is required because derivation parsing is moved out of the transaction and a pending derivation must be useful before durability.

### 13.6 `queryPathFromHashPart`

Query broker candidates and SQLite, retain only paths with the requested hash part, and return the lexicographically smallest result. This preserves deterministic behaviour if more than one candidate exists.

### 13.7 Realisations

`queryRealisationUncached()` checks the broker effective pending realisation first, then SQLite, then the overlay lower store. A pending compatible update includes the union of signatures visible at acceptance time.

### 13.8 Cache invalidation and public client epochs

Write-back store variants force the daemon worker's process-local path-info cache size to zero in version one. They maintain no positive or negative worker near-cache.

A separate cache exists in an ordinary `RemoteStore` on the client side and can survive replacement of a pooled daemon connection. A positive entry accepted by a failed broker must not survive reconnection to a new empty epoch. Add the negotiated public worker-protocol feature `volatile-store-epoch`:

1. `WriteBackLocalStore` and `WriteBackLocalOverlayStore` expose their broker epoch through a small `Store` capability.
2. A daemon worker backed by that capability advertises the feature and includes the epoch in `ClientHandshakeInfo`.
3. `RemoteStore` advertises support, records the epoch on each pooled connection, and tracks one current epoch for the store instance.
4. When a newly opened connection reports a different epoch, `RemoteStore` clears its path-info cache and removes idle connections from the old epoch. The pool validator also rejects an idle connection carrying a non-current epoch.
5. A write-back daemon rejects clients that do not negotiate the feature.

The supervisor still terminates all old daemon workers after broker failure, so in-use old-epoch connections fail rather than coexist with the replacement epoch. Same-epoch client-cache TTL behaviour is unchanged; no per-admission invalidation broadcast is added.

## 14. `LocalOverlayStore` integration

### 14.1 Lower closure collection

Replace recursive per-path registration in `LocalOverlayStore::isValidPathUncached()` with a helper that collects a complete lower-store metadata closure in memory.

The traversal:

1. starts at the requested lower path;
2. skips paths already valid in the effective upper view;
3. queries each lower `ValidPathInfo` once;
4. follows references, including self-references without recursing forever;
5. returns one `ValidPathInfos` stage.

The broker validates the group and accepts the complete closure atomically. The durable writer inserts all path rows before adding references, so map iteration order is irrelevant.

### 14.2 Explicit path registration

For `registerValidPaths(infos)`:

1. find input paths absent from the effective upper view;
2. query matching lower path infos and their required lower closures;
3. create a lower-copy stage;
4. append the caller's original stage;
5. submit both as one path registration group.

This preserves the current lower-first merge behaviour without two SQLite transactions.

### 14.3 Realisations

For `registerDrvOutputUnchecked(info)`:

1. ensure `info.outPath` is already valid in the effective upper view;
2. when it exists only in the lower store, accept its lower metadata closure first and retain that prerequisite sequence;
3. query the lower realisation with the same key;
4. create an ordered batch containing the lower realisation when present;
5. append `info`;
6. submit one batch to the broker with the output-path prerequisite sequence.

The plain write-back store likewise rejects a realisation whose output path is neither durable nor accepted.

### 14.4 Refactoring qualified base calls

The current overlay implementation uses qualified calls such as `LocalStore::registerValidPath()` and `LocalStore::registerDrvOutputUnchecked()`. Those would bypass a subclass override.

Refactor overlay registration into protected preparation helpers plus explicit durable entry points. The ordinary overlay store calls the durable entry points; the write-back overlay store submits the prepared operations to the broker. No registration path may rely on virtual dispatch hidden behind a qualified base call.

### 14.5 Output locks and existing registration coalescing

The build code does not transfer output-path locks to the broker or flusher. The required ordering is:

```text
hold output lock
write and finalise the store object
broker accepts the complete registration group
registerValidPaths() returns
release output lock
SQLite commits later
```

A second write-back worker that subsequently acquires the same output lock performs its validity and metadata queries through the broker-aware store. If SQLite has not committed yet, the broker returns the accepted metadata, so the second worker reuses the output rather than rebuilding it or treating it as unregistered.

The branch's existing `coalesce-output-registration` optimisation remains orthogonal and useful because it reduces group construction and IPC operations. The first implementation retains its current output-lock behaviour. Simplifying dynamic output locks is separate work and requires dedicated tests; it is not part of this design.

## 15. Durable writer

### 15.1 One SQLite writer

Only the broker flusher executes ordinary buffered database mutations. Additional admission threads do not write SQLite. Multiple SQLite writer threads would merely contend on SQLite's single-writer serialization and are intentionally not used.

The flusher owns the sole write-capable durable `LocalStore` connection. Broker admission queries use a bounded pool of live, non-immutable read-only SQLite connections, implemented by an internal `BrokerDatabaseReaderPool`, so independent validation handlers can read concurrently without contending on the flusher's C++ connection mutex. The initial pool bound is eight and is controlled by `registration-reader-connections`.

Daemon workers retain SQLite connections for durable reads, guarded by `query_only` outside maintenance. All write-back variant mutation entry points are either broker commands or maintenance-lease operations.

### 15.2 Durable API refactor

Refactor the current SQL body into non-virtual internal methods that cannot re-enqueue themselves:

```cpp
void LocalStore::commitPreparedRegistrationCommands(
    std::span<const PreparedRegistrationCommand> commands);
```

This method:

1. optionally calls `sync()` once for the whole flush when `sync-before-registering` is enabled;
2. opens one `SQLiteTxn`;
3. applies commands in sequence order;
4. commits once.

The ordinary `LocalStore::registerValidPaths()` still prepares one group and calls the same durable machinery synchronously. This keeps one source of SQL semantics and enables differential testing.

### 15.3 Path application

For each path-registration stage in order:

1. insert or update every path row;
2. insert prepared derivation-output mappings for newly inserted derivation paths;
3. add every reference edge;
4. continue to the next stage.

All referenced paths must already exist from an earlier durable command or have a row inserted in the current transaction.

### 15.4 Realisation application

Apply realisation batches in command order using the existing compatibility and signature-union semantics. A realisation command can share a transaction with its preceding path-registration command, but ordering rather than same-transaction placement is the correctness requirement.

### 15.5 Flush selection

The flusher wakes when any condition is true:

- the oldest pending command has waited `registration-flush-delay`;
- pending path count reaches `registration-flush-paths`;
- pending estimated bytes reaches `registration-flush-bytes`;
- a barrier or maintenance request targets pending work;
- orderly shutdown begins.

It selects the oldest complete groups up to the soft transaction limits. Commands accepted while the transaction runs form the next batch.

### 15.6 Retry policy

`SQLITE_BUSY` and `SQLITE_LOCKED` are transient. The writer retains the same immutable prefix and retries with exponential backoff capped by `registration-retry-max-delay`.

Callers whose commands are already accepted do not wait for these retries. New producers continue until the hard pending-memory limit, then block until the queue drains or the broker fails.

Errors indicating corruption, malformed prepared state, permanent I/O failure, or exhausted storage place the broker in a fatal state and notify the daemon supervisor. The daemon then follows the fail-stop policy. A fatal error cannot be reported retroactively to callers that already received acceptance.

## 16. GC lock and pending path safety

The broker holds a shared lock on the store's existing `gc.lock` whenever at least one accepted command is not durable.

The ordering for the first pending command is:

1. perform protocol-only bounds checks;
2. acquire the shared GC lock;
3. validate every filesystem and database invariant;
4. insert the command into pending indexes;
5. send the acceptance acknowledgement.

If GC already holds the exclusive lock, admission waits before acknowledgement. If admission obtains the shared lock first, GC waits until the pending queue is durable or discarded.

Concurrent validations use an admission-reservation count. The first reservation transitions the GC protection state from `unlocked` to `acquiring` and obtains the shared lock; later reservations wait for or share the held state. A rejected command drops its reservation, but the lock is not released while another validation can still publish a command.

The broker releases the shared GC lock only after:

- SQLite has committed through the latest accepted sequence at that moment;
- pending indexes for that prefix have been cleaned up; and
- no admission validation still holds a reservation that can publish new pending state.

This ensures that an output path lock may be released after broker acceptance without exposing an unregistered filesystem object to garbage collection.

## 17. Maintenance leases

Some existing operations write SQLite directly in complex control flows. They use an exclusive broker maintenance lease rather than being rewritten as asynchronous commands in the first version.

### 17.1 Begin maintenance

`BeginMaintenance(kind)` does the following atomically from the clients' perspective:

1. block new mutation admissions;
2. wait for in-progress validation that is about to accept;
3. force a flush through `lastAcceptedSequence`;
4. wait for the queue to become empty;
5. release the broker's shared GC lock;
6. grant one lease token to the requesting connection.

Queries may continue against SQLite while the lease is active. Mutation admissions wait.

### 17.2 End maintenance

After the worker completes the durable operation it sends `EndMaintenance(token)`. The broker releases the lease and resumes admissions. No broker durable cache needs clearing in the first version.

If the lease-holding connection closes before `EndMaintenance`, the broker does **not** assume that the direct SQLite operation has stopped: the worker process may still be alive after losing only its broker socket. The broker records a fatal epoch error, keeps admissions blocked, notifies the daemon parent, and relies on fail-stop supervision to terminate every worker. This trades availability for a clear single-writer boundary.

### 17.3 Deadlock avoidance

The global acquisition order is:

```text
broker maintenance lease -> drained queue -> broker releases shared gc.lock
-> worker acquires exclusive gc.lock when required
-> worker LocalStore mutex / direct SQLite transaction
-> worker releases database and gc locks -> end maintenance
```

The requesting worker must obtain the broker maintenance lease before taking its `LocalStore` state mutex, opening a direct write transaction, or acquiring the exclusive GC lock. The broker flush may need both SQLite and its existing shared GC lock; reversing either order could deadlock.

### 17.4 Nested mutations during maintenance

Some maintenance operations invoke ordinary store mutations internally. In particular, `verifyStore(..., Repair)` can repair a path and then register the repaired output. If that nested registration attempted normal broker admission, it would wait behind the maintenance lease held by its own caller.

The lease-holding worker therefore enters a worker-local, re-entrant RAII `MaintenanceWriteScope` tied to the broker-issued token. Nested maintenance operations increment a depth counter and reuse the outer lease; only the outermost scope sends `BeginMaintenance` and `EndMaintenance`. While the scope is active:

- the store serializes maintenance and other mutation entry points with a worker-local mutex;
- the `BrokerClient` SQLite connection temporarily sets `PRAGMA query_only = OFF`;
- broker-aware overrides invoked recursively by the maintenance operation call the non-virtual durable implementations synchronously instead of sending broker commands;
- normal admissions from every other worker remain blocked;
- no asynchronous command is assigned a sequence.

Before `EndMaintenance`, the scope restores `PRAGMA query_only = ON`. The broker then resumes admissions. This bypass is available only while holding the matching live lease token; it is not a URI setting or general direct-write mode.

## 18. IPC protocol

### 18.1 Transport

Use a length-prefixed binary protocol over Unix `SOCK_STREAM` sockets. Reuse the existing Nix `Source`/`Sink` and serializers for `StorePath`, `ValidPathInfo`, `DrvOutput`, and `Realisation`, while giving the broker its own protocol version and operation numbers.

Every frame contains:

```text
frame length
protocol version
request id
operation code
payload
```

Maximum frame size is `64 MiB`. Larger registration groups are rejected before allocation; this is independent from the soft transaction size.

### 18.2 Handshake

The handshake includes:

- protocol magic and version;
- canonical store directory;
- canonical state directory;
- daemon-generated random authentication cookie;
- broker epoch returned by the server.

The broker also checks peer credentials and accepts only the daemon's effective UID. The socket directory and socket modes provide the primary filesystem protection; the cookie prevents accidental connection to a stale or unrelated endpoint owned by the same UID.

### 18.3 Operations

Version one defines:

```text
AcceptPathRegistrationGroup
AcceptRealisationBatch
AddSignatures
QueryPendingPathInfo
QueryPendingValidity
SnapshotPendingPaths
SnapshotPendingReferrers
QueryPendingValidDerivers
QueryPendingDerivationOutputs
QueryPendingHashPart
QueryPendingRealisation
Barrier
BeginMaintenance
EndMaintenance
GetStats
Quiesce               // supervisor only
```

Mutation responses contain the accepted sequence. Query snapshots contain the broker epoch and snapshot sequence. Errors use Nix's structured error serialization where practical and are always associated with the request ID.

### 18.4 Concurrency

A worker's broker client leases connections from a small pool, initially capped at eight. Each connection serializes its own requests, while separate build threads can use separate connections.

Every broker socket is created with close-on-exec and is explicitly included in the daemon worker's pre-builder child-descriptor cleanup. No build subprocess may inherit a broker connection; otherwise an inherited descriptor could keep a maintenance lease or dead worker connection alive.

The broker uses one handler thread per active connection. Preparation work occurs outside the global broker-state mutex. Index publication is short and serialized. The flusher is one additional thread.

## 19. Backpressure and memory accounting

The broker estimates memory from serialized payload size plus index overhead. Exact allocator accounting is unnecessary, but the estimate must be monotonic enough to enforce a bound.

When pending memory reaches `registration-max-pending-bytes`:

1. trigger an immediate flush;
2. block new mutation admissions before assigning a sequence;
3. continue serving pending-state queries and barriers;
4. wake blocked producers when memory falls below 75% of the limit.

A single command larger than the hard limit is rejected synchronously. This prevents one request from bypassing the bound.

Backpressure occurs before acceptance, so a blocked caller has not yet received the relaxed durability guarantee and may receive a broker error normally.

## 20. Failure handling

### 20.1 Synchronous admission errors

The caller receives an error before acceptance for:

- malformed protocol input;
- oversized command;
- invalid hash algorithm;
- invalid content-address assertion;
- derivation invariant failure;
- reference cycle;
- missing reference;
- incompatible realisation;
- broker fatal or quiescing state;
- failure to acquire required runtime resources.

No pending state is published for a rejected command.

### 20.2 Lost acknowledgement

If a worker disconnects after acceptance but before reading the acknowledgement, the broker retains and eventually flushes the command. The worker operation fails because it cannot know whether acceptance occurred.

Commands are naturally safe to repeat under existing registration semantics, but version one does not reconnect and retry a mutation automatically. This avoids requiring cross-connection request deduplication.

### 20.3 Broker fatal state

On a non-transient writer failure, loss of a maintenance owner, or another fatal invariant violation the broker:

1. records the first fatal error;
2. blocks admissions and maintenance transitions;
3. fails worker mutation and query requests with that error rather than serving a potentially incoherent epoch;
4. closes the worker listener and notifies the parent control channel;
5. keeps only the supervisor control channel and diagnostic state alive until the parent terminates the daemon instance.

### 20.4 Epoch changes

A new broker process always chooses a new random epoch and starts with an empty pending queue. Broker clients inside daemon workers do not reconnect automatically: a disconnect, unavailable broker, or response carrying an unexpected epoch is a hard store error and is never interpreted as a missing path or realisation. The supervisor terminates those workers.

An external `RemoteStore` may later open a new public daemon connection. Its negotiated `volatile-store-epoch` handling clears client-side path metadata before that new connection is admitted to the pool, so accepted-but-lost state from the previous epoch cannot be returned locally.

## 21. Class and source layout

Use the following source boundaries:

```text
src/libstore/include/nix/store/registration-broker-protocol.hh
src/libstore/registration-broker-protocol.cc
    Wire types, framing, serialization, protocol versioning.

src/libstore/include/nix/store/registration-broker-client.hh
src/libstore/registration-broker-client.cc
    Thread-safe client, connection pool, mutation and query API.

src/libstore/include/nix/store/registration-broker.hh
src/libstore/registration-broker.cc
    Broker state, indexes, admission, maintenance, server, flusher.

src/libstore/include/nix/store/registration-broker-database.hh
src/libstore/registration-broker-database.cc
    Dedicated durable writer and live read-only broker database connections.

src/libstore/include/nix/store/write-back-local-store.hh
src/libstore/write-back-local-store.cc
    Local store config and broker-aware overrides.

src/libstore/include/nix/store/write-back-local-overlay-store.hh
src/libstore/write-back-local-overlay-store.cc
    Overlay config, closure preparation, broker-aware overrides.
```

`WriteBackLocalStore : LocalStore` and `WriteBackLocalOverlayStore : LocalOverlayStore` each own a composed `WriteBackRegistrationSupport` helper for broker queries, mutation submission, epoch exposure, and maintenance depth. They do not form a multiple-inheritance diamond through one another.

Existing files require focused refactors:

### `src/libstore/local-store.cc` and `local-store.hh`

- split preparation from durable SQL application;
- add ordered prepared command types;
- add non-virtual durable batch entry point;
- add internal broker database access roles and the `query_only` maintenance guard;
- centralize current insert/update merge semantics for reuse by the broker model and differential tests.

### `src/libstore/local-overlay-store.cc` and header

- replace recursive registration with closure collection;
- expose protected lower-layer preparation helpers;
- remove qualified base calls from paths that a write-back subclass must intercept;
- keep ordinary overlay behaviour synchronous through the durable entry point.

### `src/nix/unix/daemon.cc`

- detect write-back config;
- acquire and retain the broker-mode lock before forking;
- spawn and supervise the broker;
- inject endpoint/cookie/epoch into forked workers;
- track broker and worker PIDs;
- coordinate orderly and fatal shutdown.

### Public worker protocol and `RemoteStore`

Focused changes to `store-api.hh`, `worker-protocol.hh`, `worker-protocol.cc`, `worker-protocol-connection.cc`, `daemon.cc`, `remote-store.hh`, `remote-store-connection.hh`, and `remote-store.cc`:

- add the negotiated `volatile-store-epoch` feature and optional handshake field;
- expose an optional volatile epoch from broker-backed stores;
- clear the remote path-info cache and stale pooled connections when the epoch changes;
- require epoch-aware clients for the write-back schemes.

### Store registration and build files

- register both new URI schemes;
- add the `write-back-store` experimental feature and documentation;
- include new sources in Meson and generated store documentation;
- add no SQLite migration or persistent queue table.

## 22. Testing strategy

### 22.1 Pure unit tests

Test prepared registration and in-memory merge logic without IPC:

- new path insertion;
- existing path field updates;
- registration-time and deriver preservation;
- reference union;
- `registerValidPaths()` signature replacement;
- `addSignatures()` signature union;
- derivation output mappings only on first insertion;
- same-group cycle rejection;
- cross-group dependency ordering;
- compatible and incompatible realisations;
- cleanup of indexes after partial prefix commits.

### 22.2 Differential database tests

Generate ordered command sequences and apply them to:

1. ordinary `LocalStore` synchronously;
2. the prepared durable batch API with varied transaction boundaries.

Compare all relevant tables and public query results. This is the primary guard that batching does not change sequential semantics.

### 22.3 Broker concurrency tests

Use a temporary store and multiple client processes/threads to verify:

- globally monotonic acceptance sequences;
- cross-client visibility before commit;
- concurrent registrations of the same path;
- acceptance while a flush is in progress;
- later updates to a path in the flushing prefix;
- query correctness across commit and pending-index eviction;
- hard-limit backpressure;
- barrier ordering;
- maintenance lease exclusion, nesting, and fail-stop handling when the lease owner disconnects;
- nested repair registration through `MaintenanceWriteScope`;
- rejection of any direct SQLite write attempted outside broker startup or maintenance.

### 22.4 Failure-injection tests

Add test-only synchronization gates at:

```text
after admission, before flush selection
after selecting a prefix, before BEGIN
after SQLite commit, before pending-index eviction
```

The harness also needs controls to fail the next commit and read exact broker counters. These controls are exposed only through test support or a private inherited test-control descriptor, not production settings or environment variables.

Use them to test:

- caller return before commit;
- broker-aware query visibility while commit is paused;
- no commit/eviction read gap;
- retry after transient busy/locked errors;
- daemon fail-stop after fatal broker error;
- crash loss followed by successful rebuild;
- normal shutdown flush.

### 22.5 GC tests

- pause the writer with a pending output and start GC in another daemon client;
- verify GC blocks before deleting or tracing the pending path;
- release the writer, verify durability, then verify GC proceeds;
- test registration arriving while GC holds the exclusive lock;
- test overlay `queryGCReferrers()` with pending upper references and lower-only references.

### 22.6 Overlay tests

Extend the existing functional overlay suite:

- lower closure copy-up is one accepted group;
- all closure paths are visible from another client before commit;
- lower-first metadata merge matches ordinary `LocalOverlayStore`;
- pending derivation output maps are queryable;
- pending and lower realisations merge correctly;
- GC and remount behaviour is unchanged after durability.

### 22.7 Daemon integration tests

- two independent daemon client processes share pending state;
- with an external SQLite write lock held, registration acknowledgement still completes and another worker can query the accepted path;
- after one worker accepts a registration and releases an output lock, a second worker acquires the lock and observes the path without rebuilding;
- a multi-client burst produces substantially fewer SQLite commits than accepted registration groups;
- SQLite tracing or test instrumentation confirms normal daemon workers execute no registration DML;
- direct ordinary `local` access is rejected while the broker runs;
- a second broker for the same state directory is rejected;
- broker death terminates daemon workers and causes daemon failure;
- daemon restart creates a new epoch and reads only SQLite-durable state;
- one long-lived `RemoteStore` reconnects after that restart, clears old positive path metadata, and discards old pooled connections;
- killing a maintenance-lease owner fails the complete daemon epoch instead of reopening admissions;
- `verifyStore()` without repair holds maintenance because it may invalidate paths or update missing fields;
- `--stdio` mode starts and stops a broker correctly.

### 22.8 Performance tests

Extend `register-valid-paths-bench.cc` and add a daemon-level benchmark recording:

- accepted groups and path operations;
- SQLite transaction count;
- paths and bytes per transaction;
- admission latency percentiles;
- time from acceptance to durability;
- pending high-water bytes;
- busy retry count and duration;
- maintenance barrier count and duration.

Compare ordinary local, ordinary overlay, write-back local, and write-back overlay under 1, 8, and 32 concurrent clients.

## 23. Observability

The broker exposes `GetStats` and emits one summary at debug level on shutdown:

```text
accepted commands
accepted path operations
committed transactions
mean/max paths per transaction
mean/max bytes per transaction
current/max pending bytes
acceptance-to-durability latency histogram
SQLite busy retry count and cumulative delay
barrier count
maintenance lease count
fatal error state
```

A debug log line includes the broker epoch and durable watermark when a flush commits. Normal log levels do not emit one line per registration.

## 24. Security considerations

The broker does not extend privileges beyond the daemon: daemon workers already execute trusted store operations. Nevertheless:

- the socket directory is `0700` and socket is `0600`;
- peer UID must equal the daemon UID;
- a random cookie binds workers to the broker instance;
- frame and collection sizes are bounded before allocation;
- the broker reparses and validates path metadata rather than trusting prepared SQL operations from the worker;
- no client can submit raw SQL;
- supervisor-only operations require the parent control channel, not merely the public broker socket.

## 25. Rejected alternatives

### 25.1 Per-worker asynchronous cache

This reduces transactions generated by one client but leaves other daemon workers unable to see pending paths. Releasing output locks before SQLite commit would then permit redundant builds and unsafe interaction with GC.

### 25.2 Multiple asynchronous writer threads

SQLite serializes writes. Multiple writers preserve the lock-contention problem and make ordering harder. Concurrent admission plus one writer provides the useful parallelism.

### 25.3 Holding output path locks until background commit

This preserves correctness but keeps SQLite latency indirectly on competing build paths, requires transferring lock ownership into a background component, and does not make pending metadata queryable.

### 25.4 Parent-process broker thread

Starting threads in the daemon parent before it repeatedly forks workers introduces fork-with-threads hazards. A supervised broker process isolates its threads and SQLite connection.

### 25.5 SQLite-only queue table

Writing a queue record to SQLite before returning would still acquire a SQLite write lock and therefore would not remove the contention being optimized.

### 25.6 Persistent external journal

A journal could recover accepted commands after a crash, but journal fsync and replay complexity conflict with the explicitly acceptable loss model. It can be added later as a separate durability mode.

## 26. Implementation boundary

The feature is opt-in through the two new store schemes. Existing schemes and database files remain compatible because the SQLite schema is unchanged.

The first implementation is complete when both new store schemes satisfy this document with no changes to ordinary `local` or `local-overlay` semantics.

The following are explicitly deferred:

- reconnecting workers to a restarted broker;
- persistent queue recovery;
- shared-memory query indexes;
- automatic tuning of flush thresholds;
- broker use outside `nix daemon`;
- buffering arbitrary future local-store mutations without an explicit audit.
