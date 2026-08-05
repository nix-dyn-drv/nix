# Non-overlay write-back registration broker

**Date:** 2026-08-05
**Status:** Approved prototype design
**Target branch:** `slim-on-master`
**Source design:** `2026-08-05-daemon-wide-path-registration-broker-design.md`

## Summary

Implement the non-overlay portion of the daemon-wide write-back path registration broker. The prototype adds an opt-in `local-writeback` store that acknowledges metadata registration after a daemon-wide broker has validated and published it in memory, while a single background writer commits accepted commands to SQLite in coalesced transactions.

The primary validation workload is `~/Projects/nix/shinobi`, specifically `crates/nix-ninja/src/jit.rs::stage_file()`. That function makes repeated worker-protocol `AddToStore` calls for content-addressed files. `LocalStore::addToStoreFromDump()` must continue to write, canonicalize, and finalize each filesystem object synchronously, but the subsequent `registerValidPath()` must stop waiting for a SQLite transaction.

The lifecycle is:

```text
filesystem object finalized
    -> metadata validated and accepted by broker
    -> metadata visible to every broker-aware daemon worker
    -> metadata committed by one background SQLite writer
```

A successful registration means accepted, not durable. Accepted metadata can be lost if the daemon or broker terminates before commit. The filesystem object may remain as unregistered garbage and can be recreated or registered again. SQLite must remain transactionally valid.

This prototype supports content-addressed paths and derivations end to end. Builds can consume pending `.drv` metadata without a durability barrier. The broker exposes pending path information, references, derivation output mappings, and realisations while its writer continues in the background.

## Scope

### Included

- A `local-writeback` store URI scheme gated by a `write-back-store` experimental feature.
- Broker startup and supervision for Unix-socket and `nix daemon --stdio` modes.
- Daemon-wide registration acceptance and pending-state queries across forked workers.
- One continuously running background SQLite writer.
- Atomic `registerValidPaths()` groups and coalescing of multiple complete groups into one transaction.
- Full `ValidPathInfo` merge behavior, including `ca`, references, signatures, registration time, and deriver behavior matching sequential `LocalStore` calls.
- Content-address validation for flat, recursive, text, and derivation paths.
- Prepared static derivation output mappings for pending `.drv` paths.
- Brokered realisation registration and pending realisation queries.
- Brokered `addSignatures()` with sequential union semantics.
- The pending-aware query surface required by local builds.
- GC protection and maintenance leases for destructive database operations.
- Exclusive broker mode, so broker-aware and ordinary direct local-store access cannot be mixed.
- Queue bounds, retry behavior, metrics, and deterministic test pause points.
- Unit, broker, daemon integration, failure-injection, CA, and Shinobi validation tests.

### Deferred

- `local-overlay-writeback` and every lower-layer copy-up behavior.
- Public worker-protocol `volatile-store-epoch` negotiation and transparent `RemoteStore` cache invalidation after daemon restart.
- Reconnecting old daemon workers to a replacement broker.
- Persistent queue recovery or an external journal.
- Windows support.
- Asynchronous filesystem object creation or NAR ingestion.
- Same-epoch push invalidation of external client caches.
- Shared-memory indexes and automatic tuning.

Because public epoch negotiation is deferred, a broker failure terminates the complete daemon epoch and existing clients fail. Validation must restart external client processes together with the daemon rather than relying on a long-lived `RemoteStore` instance to reconnect safely.

## User-visible behavior

The store is selected as:

```text
local-writeback://...
```

It accepts the normal local-store path and query parameters plus write-back tuning settings. It cannot be opened directly. Its configuration must contain a private endpoint injected by `nix daemon`; otherwise opening it fails with an error explaining that `local-writeback` must be used through a daemon configured with the same scheme.

The initial settings are:

| Setting | Default | Purpose |
|---|---:|---|
| `registration-reader-connections` | `8` | Maximum concurrent live SQLite readers used during admission. |
| `registration-flush-delay` | `100 ms` | Maximum coalescing delay after the oldest pending command arrives. |
| `registration-flush-paths` | `2048` | Trigger an immediate flush at this many pending path operations. |
| `registration-flush-bytes` | `16 MiB` | Trigger an immediate flush at this estimated pending size. |
| `registration-transaction-paths` | `16384` | Soft path-operation limit for one transaction. |
| `registration-transaction-bytes` | `64 MiB` | Soft prepared-payload limit for one transaction. |
| `registration-max-pending-bytes` | `256 MiB` | Hard queue bound. |
| `registration-retry-max-delay` | `1 s` | Maximum delay between transient SQLite retry attempts. |

A group is never split to meet a soft transaction limit. An oversized group is committed alone. A single command exceeding the hard pending bound or the 64 MiB IPC frame bound is rejected before acceptance.

## Consistency contract

The broker chooses a random epoch at startup and assigns monotonically increasing 64-bit sequence numbers to accepted commands.

```text
submitted -> validated -> accepted(sequence) -> durable(sequence)
```

Acceptance linearizes when the complete immutable command has been appended to the queue and all pending indexes have been updated under the broker state mutex. The acknowledgement is sent afterward.

Durability linearizes at the SQLite commit containing that command. The broker publishes `lastAcceptedSequence`, `lastDurableSequence`, and the epoch. A barrier for sequence `S` finishes when `lastDurableSequence >= S`.

The writer applies commands strictly in sequence order and commits only complete registration groups. It may commit several groups in one transaction. Every durable prefix is dependency-closed.

After acceptance, every broker-aware daemon worker must observe the accepted state. This includes complete path metadata, pending references, static derivation output mappings, and compatible realisations. An ordinary direct local-store process is not broker-aware and is excluded by the mode lock.

### Reference ordering

A path registration can reference only paths that are:

1. already durable;
2. accepted at a lower sequence;
3. in the same registration group; or
4. the path itself where current Nix semantics permit a self-reference.

A reference to a future group is rejected. Cycles within one group are rejected before acceptance. These rules allow the writer to commit any complete queue prefix without reordering commands.

### Sequential path semantics

The effective pending view and durable writer must produce the same result as ordinary `LocalStore::registerValidPaths()` calls executed sequentially in acceptance order. The implementation centralizes insert/update merge logic so the broker model, ordinary local store, and writer use one definition.

In particular:

- `registrationTime == 0` is normalized once when a still-new path is accepted.
- A later update preserves fields that ordinary `LocalStore::updatePathInfo()` preserves, including the original registration time and deriver.
- Mutable metadata fields follow the existing conditional update behavior exactly.
- References accumulate through registration.
- Static derivation output mappings are generated only when a derivation path is first inserted.
- Registration signature behavior remains distinct from `addSignatures()` union behavior.
- Repeating an accepted command after a lost acknowledgement remains safe under existing registration semantics, although the client does not retry automatically.

### Realisation semantics

`registerDrvOutputUnchecked()` becomes an ordered broker command. Before acceptance:

- its output path must be durable or accepted;
- a durable or pending realisation with the same `DrvOutput` must be compatible;
- compatible signatures are unioned into the effective pending realisation;
- incompatible registrations fail synchronously.

The writer cannot apply a realisation before the path-registration sequence on which its output depends. `queryRealisationUncached()` returns the effective pending realisation before consulting SQLite.

## Architecture

```text
                                 supervised child
                            +------------------------+
 daemon worker A ----------| broker IPC handlers    |
 daemon worker B ----------| admission + queries    |
 daemon worker C ----------| pending indexes        |
                            |            |           |
                            | one flusher thread     |
                            +------------|-----------+
                                         |
                                         | sole ordinary writer
                                         v
                                   SQLite store DB
```

### Daemon supervisor

Before accepting clients, `runDaemon()` detects `WriteBackLocalStoreConfig`, acquires the exclusive broker-mode lock, forks the broker, waits for readiness, receives its endpoint/cookie/epoch, and injects the private endpoint into the parsed configuration.

The broker is started before the daemon parent creates threads that would make subsequent `fork()` unsafe. Socket-mode workers continue to be forked per client. They close supervisor-only descriptors and open the configured write-back store using the injected endpoint. `--stdio` starts the same broker first and then opens one broker-aware store in the supervisor/request process.

An unexpected broker exit is fatal. The parent stops accepting clients, terminates tracked workers, and exits non-zero so the service manager can create a new complete epoch. Orderly shutdown asks the broker to quiesce and flush before releasing the mode lock. Forced shutdown follows the documented loss semantics.

### Broker process

The broker opens:

- one write-capable durable `LocalStore` connection for its flusher;
- a bounded pool of live read-only SQLite connections for admission preparation;
- the existing `gc.lock` in shared mode while work may become or remain pending;
- a private Unix listener under `<state-dir>/registration-broker`.

Each broker connection has one handler thread and at most one request in flight. Handler threads perform parsing, filesystem/derivation validation, and durable reads concurrently. Final merge, ordering validation, sequence assignment, queue insertion, and index publication are serialized briefly under the state mutex. One separate flusher thread performs all buffered SQLite writes.

### Write-back local store

`WriteBackLocalStore` derives from `LocalStore` and composes a `WriteBackRegistrationSupport` helper. The base local store remains responsible for filesystem object creation and durable reads. The helper owns the broker client pool, mutation submission, pending queries, maintenance depth, and epoch checks.

The write-back store overrides all metadata mutations and reads that can observe accepted state. It forces its process-local path-info cache size to zero. The first version has no worker-local positive or negative metadata cache.

## Commands and preparation

The accepted queue contains immutable commands:

```cpp
using RegistrationCommand = std::variant<
    PreparedPathRegistrationGroup,
    PreparedRealisationBatch,
    AddSignaturesCommand>;
```

One call to `registerValidPaths()` creates one path group and one sequence. A realisation batch is ordered and has one sequence. `addSignatures()` has one sequence.

### Path registration admission

Admission performs:

1. protocol and collection bounds checks;
2. acquisition of an admission reservation and shared GC protection;
3. a snapshot of the durable watermark and relevant pending entries;
4. concurrent durable reads for base metadata and unresolved references;
5. SHA-256, content-address, path, and reference validation;
6. topological validation of the group;
7. parsing and invariant checking for still-new `.drv` paths;
8. preparation of static derivation output mappings outside the write transaction;
9. a final merge against the latest pending state under the broker mutex;
10. a durable-watermark retry if a concurrent commit invalidated durable observations;
11. normalization, sequence assignment, queue insertion, and index publication.

New-path-only validation errors are raised only if the path remains new at the final merge. If an earlier concurrent command made it an update, admission follows ordinary update behavior. A concurrently accepted command is handled by rereading pending state before publication.

### CA behavior

`LocalStore::addToStoreFromDump()` remains synchronous through hashing, reference scanning, destination path computation, output locking, object restoration, metadata canonicalization, and optimization. Only `registerValidPath()` changes to broker acceptance for the write-back subclass.

For the Shinobi `stage_file()` flow:

- flat Text CA content is written and finalized before admission;
- the returned pending `ValidPathInfo` includes its content address and NAR metadata;
- the daemon's immediate `queryPathInfo()` response is served from the broker if SQLite has not committed;
- later `.drv` registrations may reference the accepted staged path;
- later builds can query the pending `.drv` path and its prepared output mappings without forcing durability.

Flat, NAR-recursive, text, and derivation CA forms use the same acceptance path. No raw SQL or client-supplied prepared database operation crosses the IPC boundary.

## Pending indexes and reads

The broker stores the ordered command deque plus materialized effective indexes:

```text
StorePath -> effective pending ValidPathInfo
reference path -> pending referrer paths
output path -> pending valid derivation paths
derivation path -> pending static output map
hash part -> pending store path candidates
DrvOutput -> effective pending realisation
```

Each entry tracks the first and latest touching sequences and enough per-command contribution information to remove a committed prefix without removing a later pending update. Commands selected for a flush remain in every index until SQLite commit, durable-watermark advancement, and cleanup complete.

Read ordering is:

- validity: durable SQLite, broker pending, durable SQLite recheck;
- path info: broker effective pending value, then durable SQLite;
- all valid paths: broker snapshot followed by SQLite and set union;
- referrers: broker snapshot followed by SQLite and set union;
- valid derivers and set-valued derivation queries: broker/SQLite union;
- exact static output mapping: pending mapping takes precedence, otherwise SQLite;
- hash part: combine candidates and return the lexicographically smallest matching path;
- realisation: broker effective pending value, then SQLite.

The SQLite recheck and snapshot rules close commit/eviction gaps. Bulk validity requests use one broker request and one SQLite recheck set rather than one IPC call per path.

## Durable writer

`LocalStore` gains prepared, non-virtual durable entry points that cannot call virtual write-back overrides and enqueue themselves again. Ordinary `LocalStore::registerValidPaths()` prepares one group and commits it synchronously through the same machinery. This preserves one SQL implementation for ordinary and write-back stores.

The flusher wakes when the oldest command reaches the flush delay, a path or byte threshold is reached, a barrier/maintenance request targets pending work, or shutdown begins. It selects the oldest complete commands up to the soft transaction limits and copies their immutable prepared representation.

Outside the broker mutex it opens one `SQLiteTxn`, applies commands in sequence order, and commits once. Path groups insert or update path rows, add prepared derivation mappings for newly inserted derivations, and then add references. Realisations and signature commands use their existing compatibility and merge semantics.

Registrations accepted while SQLite is busy receive higher sequences and remain queryable. `SQLITE_BUSY` and `SQLITE_LOCKED` retain and retry the same prefix with exponential backoff. After commit, the flusher advances the durable watermark and removes only contributions no longer needed by later commands.

## Exclusive mode and maintenance

`<state-dir>/db/write-back-mode.lock` excludes ordinary and broker modes:

- ordinary `LocalStore` instances hold a shared lock for their lifetime;
- the daemon supervisor holds the exclusive lock for the complete write-back epoch;
- broker reader/writer and daemon worker roles are private capabilities inherited or injected by the supervisor, never URI settings;
- broker-aware worker SQLite connections are query-only outside an authenticated maintenance scope.

Consequently a write-back daemon fails to start while an ordinary local store is open, ordinary local access fails while write-back mode is active, and a second broker cannot start for the same state directory.

The broker acquires the existing `gc.lock` shared before an admission can publish pending state. It releases that lock only after the queue is empty, indexes are cleaned, and no admission reservation can publish another command. GC therefore cannot delete an accepted filesystem object.

Garbage collection, explicit deletion/invalidation, every `verifyStore()` invocation, database vacuuming, and build-trace deletion use an exclusive maintenance lease:

1. block new admissions;
2. wait for active admission reservations;
3. flush through the current accepted watermark;
4. release the broker's shared GC lock;
5. grant one lease token;
6. let the worker temporarily disable SQLite query-only mode and execute existing durable logic;
7. restore query-only mode, end the lease, and resume admissions.

The worker uses a re-entrant `MaintenanceWriteScope`, so nested registration during repair executes synchronously under the same lease instead of deadlocking on broker admission. Losing the maintenance owner's connection is fatal to the epoch because the broker cannot prove that direct database mutation stopped.

## IPC and security

The broker uses a versioned, length-prefixed binary protocol over Unix `SOCK_STREAM`. Frames carry length, protocol version, request ID, operation, and payload. Existing Nix serializers are reused for store paths, path metadata, derivation outputs, and realisations where possible.

Version one includes:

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
Quiesce
```

The socket directory is mode `0700`, the socket is `0600`, peer credentials must match the daemon effective UID, and a random cookie binds clients to the current broker. Frame and collection lengths are checked before allocation. Worker sockets and pooled broker connections are close-on-exec and are not inherited by builders.

## Backpressure and failures

Estimated serialized payload and index overhead count toward the pending-memory limit. At the limit, the broker triggers a flush and blocks new mutations before assigning a sequence. Producers resume below 75% of the bound. Queries and barriers continue while producers are blocked.

Synchronous rejection occurs before publication for malformed or oversized input, invalid hashes or CA assertions, derivation invariant failures, cycles, missing references, incompatible realisations, quiescing/fatal state, or inability to acquire required locks/resources.

If a connection is lost after acceptance but before acknowledgement, the command remains queued and is eventually committed. The client fails because it cannot know whether acceptance happened and does not retry automatically.

A permanent writer failure records the first fatal error, rejects new work, closes the worker listener, notifies the supervisor, and causes fail-stop daemon shutdown. Previously acknowledged commands cannot be retroactively failed. A forced broker/daemon/machine failure may discard them; the database remains at its last committed prefix.

## Observability and test controls

`GetStats` reports:

- accepted commands and path operations;
- committed transactions;
- current/mean/maximum paths and bytes per transaction;
- current and maximum pending bytes;
- acceptance-to-durability latency;
- SQLite busy retry count and cumulative delay;
- barrier and maintenance counts;
- accepted and durable watermarks;
- fatal state and broker epoch.

Test support adds deterministic gates:

```text
after admission, before flush selection
after prefix selection, before SQLite BEGIN
after SQLite commit, before index eviction
```

It also supports failing the next commit and reading exact counters. These controls are available only to the test harness through private test support, not production URI parameters or environment variables.

## Testing strategy

### Unit tests

Test the shared prepared/merge model without IPC:

- new and existing path registration;
- registration time and deriver preservation;
- mutable field updates and reference accumulation;
- registration signatures versus `addSignatures()` union;
- Text, flat, and recursive CA assertions;
- `.drv` parsing and static output mappings only on first insertion;
- same-group cycles and cross-group reference ordering;
- compatible/incompatible realisations and path prerequisites;
- removal of a committed prefix while later commands touch the same keys.

Test protocol round trips and all frame/collection bounds independently.

### Durable differential tests

Apply the same ordered command sequence to an ordinary `LocalStore` synchronously and to the prepared batch API under varied transaction boundaries. Compare public queries and relevant database tables. This guards against changed sequential semantics caused by batching.

### Broker concurrency and failure tests

With temporary store/state directories and multiple broker clients, verify:

- globally monotonic sequences;
- cross-client visibility before commit;
- updates accepted while a prefix touching the same path is flushing;
- no query gap across commit and eviction;
- pending `.drv` output mappings and realisations;
- backpressure and barrier ordering;
- transient retry and permanent fail-stop behavior;
- shared GC protection and maintenance lease exclusion.

### Daemon and CA integration tests

Start `nix daemon` with `local-writeback` and verify:

- direct opening without a daemon endpoint fails;
- ordinary direct local access and a second broker are rejected;
- while the writer is paused, `AddToStore` returns and another daemon worker can query the complete CA path;
- a pending Text-CA `.drv` can reference pending staged files and can be built before SQLite commits;
- pending output paths and realisations are visible from another worker;
- an external connection holding SQLite's write lock does not block broker admission;
- GC blocks until accepted paths are durable;
- broker death terminates daemon workers and leaves SQLite valid;
- normal shutdown flushes, while forced shutdown loses only the uncommitted suffix;
- ordinary `local` tests remain unchanged.

### Performance and Shinobi validation

A synthetic 32-client burst must reduce SQLite transaction count by at least 90% relative to ordinary `LocalStore`, while reporting materially lower `AddToStore` admission latency under an externally held SQLite write lock.

Run a Shinobi scenario that exercises `crates/nix-ninja/src/jit.rs::stage_file()` around line 4420. It must:

- complete correct builds through the write-back daemon;
- stage CA source files without waiting for individual SQLite commits;
- register `.drv` paths whose references may still be pending;
- build from pending metadata without an implicit durability barrier;
- show multiple accepted registrations per committed transaction in broker statistics.

## Completion criteria

The prototype is complete when:

1. `local-writeback` works through both socket-mode and stdio daemons.
2. Shinobi's targeted `stage_file()` workflow succeeds with full CA derivation and realisation behavior.
3. A registration acknowledgement and cross-worker query both complete while SQLite commit is deliberately blocked.
4. Builds consume pending `.drv` metadata without waiting for a durability barrier.
5. GC cannot collect pending paths and destructive maintenance cannot race the writer.
6. Crash tests demonstrate loss of only the uncommitted suffix and a transactionally valid database.
7. The 32-client burst coalesces at least 90% of registration transactions.
8. Existing ordinary `local` behavior and its relevant test suites still pass.
