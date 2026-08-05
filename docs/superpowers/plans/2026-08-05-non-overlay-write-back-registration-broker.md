# Non-overlay Write-back Registration Broker Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Add an opt-in, daemon-only `local-writeback` store that accepts fully validated path, CA derivation, realisation, and signature metadata into a daemon-wide pending view, then commits accepted commands through one coalescing SQLite writer without making builds wait for durability.

**Architecture:** Refactor `LocalStore` registration into shared prepare/commit primitives, build a broker state machine and SQLite flusher around those primitives, expose the broker through authenticated Unix IPC, and wrap `LocalStore` with pending-aware mutation/query overrides. `nix daemon` owns the broker epoch, holds the exclusive mode lock, and fails the complete epoch if the broker exits.

**Tech Stack:** C++23, Nix `Store`/`LocalStore`, Nix worker and serialisation primitives, SQLite, Unix domain sockets and process supervision, Meson, GoogleTest, Nix functional tests, Bash benchmark harnesses.

## Global Constraints

- Implement only `local-writeback`; do not add overlay-store copy-up or public worker-protocol epoch negotiation.
- Treat an acknowledgement as broker acceptance, not SQLite durability. The broker and complete daemon epoch fail together.
- Keep filesystem ingestion synchronous. Only metadata registration becomes write-back.
- Preserve ordinary `local` semantics by making ordinary registration use the same prepared durable primitives synchronously.
- Never split one `registerValidPaths()` group across SQLite transactions.
- Keep accepted commands and all contributions to the pending indexes until their SQLite transaction commits.
- Permit builds and queries to consume pending paths, derivations, static output maps, and realisations without a durability barrier.
- Use test-only constructor dependencies and in-process gates for deterministic pauses; do not expose failure injection in store URI settings or environment variables.
- Keep mode-role and broker-endpoint capabilities private to the daemon. They must not be user-settable URI query parameters.
- Follow test-driven development for every task: add the narrow failing test, observe the expected failure, implement the minimum production behavior, rerun the narrow test, then run the affected suite.
- Run formatting and `git diff --check` before every commit. Preserve the user's untracked `2026-08-05-daemon-wide-path-registration-broker-design.md`.

---

## Task 1: Shared Prepared Registration Model

**Files:**

- Create: `src/libstore/include/nix/store/registration-command.hh`
- Create: `src/libstore/registration-command.cc`
- Create: `src/libstore-tests/registration-command.cc`
- Modify: `src/libstore/include/nix/store/meson.build`
- Modify: `src/libstore/meson.build`
- Modify: `src/libstore-tests/meson.build`

- [ ] **Step 1: Add failing merge and graph tests**

  Cover insert normalization, update preservation, conditional mutable-field updates, reference accumulation, registration-signature replacement, explicit signature union, same-group reference ordering, same-group cycles, cross-group missing references, and compatible/incompatible realisations. Construct `ValidPathInfo` values directly so this test has no SQLite or IPC dependency.

  Use the following public value model in the tests:

  ```cpp
  using BrokerSequence = uint64_t;

  enum class PathRegistrationDisposition : uint8_t {
      Insert,
      Update,
  };

  using PreparedDerivationOutputs = std::map<OutputName, StorePath>;

  struct PreparedPathRegistration
  {
      ValidPathInfo info;
      PathRegistrationDisposition disposition;
      PreparedDerivationOutputs staticOutputs;
  };

  struct PreparedPathRegistrationGroup
  {
      std::vector<PreparedPathRegistration> paths;
      uint64_t estimatedBytes = 0;
  };

  struct PreparedRealisationBatch
  {
      std::vector<Realisation> realisations;
      std::map<DrvOutput, BrokerSequence> pathPrerequisites;
      uint64_t estimatedBytes = 0;
  };

  struct AddSignaturesCommand
  {
      StorePath path;
      std::set<Signature> signatures;
      uint64_t estimatedBytes = 0;
  };

  using PreparedRegistrationCommand = std::variant<
      PreparedPathRegistrationGroup,
      PreparedRealisationBatch,
      AddSignaturesCommand>;
  ```

- [ ] **Step 2: Run the narrow test and confirm it fails to compile**

  Run:

  ```bash
  nix develop -c meson compile -C builddir nix-store-tests
  ```

  Expected: compilation fails because `nix/store/registration-command.hh` and its helpers do not exist.

- [ ] **Step 3: Implement pure sequential merge helpers**

  Add these non-I/O functions:

  ```cpp
  struct EffectivePathRegistration
  {
      ValidPathInfo info;
      PathRegistrationDisposition disposition;
  };

  EffectivePathRegistration mergePathRegistration(
      std::optional<ValidPathInfo> base,
      const ValidPathInfo & incoming,
      time_t acceptedAt);

  UnkeyedRealisation mergeRealisation(
      std::optional<UnkeyedRealisation> base,
      const UnkeyedRealisation & incoming);

  void validateRegistrationGraph(
      const PreparedPathRegistrationGroup & group,
      const StorePathSet & earlierOrDurablePaths);

  uint64_t estimateRegistrationCommandBytes(
      const PreparedRegistrationCommand & command);
  ```

  Mirror current `LocalStore::addValidPath()`, `LocalStore::updatePathInfo()`, `LocalStore::registerValidPaths()`, `LocalStore::addSignatures()`, and `LocalStore::registerDrvOutputUnchecked()` behavior exactly. Normalize a zero registration time only for a still-new insertion. For updates, retain the durable/effective registration time and deriver, perform the same conditional scalar updates as `updatePathInfo()`, and union references. Keep path-registration signatures distinct from `AddSignaturesCommand` union semantics.

- [ ] **Step 4: Make the pure model tests pass**

  Run:

  ```bash
  nix develop -c meson compile -C builddir nix-store-tests
  builddir/src/libstore-tests/nix-store-tests --gtest_filter='RegistrationCommand*'
  ```

  Expected: all `RegistrationCommand*` tests pass.

- [ ] **Step 5: Format, verify, and commit**

  Run:

  ```bash
  nix develop -c meson compile -C builddir nix-store-tests
  nix develop -c treefmt src/libstore/include/nix/store/registration-command.hh src/libstore/registration-command.cc src/libstore-tests/registration-command.cc
  git diff --check
  git add src/libstore/include/nix/store/registration-command.hh src/libstore/registration-command.cc src/libstore-tests/registration-command.cc src/libstore/include/nix/store/meson.build src/libstore/meson.build src/libstore-tests/meson.build
  PRE_COMMIT_ALLOW_NO_CONFIG=1 git commit -m "libstore: model prepared registration commands"
  ```

## Task 2: Prepared LocalStore Admission and Durable Batch API

**Files:**

- Modify: `src/libstore/include/nix/store/local-store.hh`
- Modify: `src/libstore/local-store.cc`
- Create: `src/libstore-tests/local-store-registration-batch.cc`
- Modify: `src/libstore-tests/meson.build`

- [ ] **Step 1: Add failing differential tests**

  Open two temporary local stores. Apply an ordered sequence synchronously to the first. Prepare the same path groups, realisations, and signature additions against the second, commit them under transaction boundaries of one command, several commands, and one oversized group, then compare:

  - `queryPathInfo()` fields and references;
  - `queryValidDerivers()`;
  - `queryStaticPartialDerivationOutputMap()`;
  - `queryRealisation()` and signature unions;
  - relevant `ValidPaths`, `Refs`, `DerivationOutputs`, and `Realisations` rows.

  Include Text CA, flat CA, recursive CA, and a valid Text-CA `.drv`. Verify static outputs are generated only for a still-new derivation insertion.

- [ ] **Step 2: Observe the missing API failure**

  Run:

  ```bash
  nix develop -c meson compile -C builddir nix-store-tests
  ```

  Expected: the differential test fails to compile because the prepared LocalStore API is absent.

- [ ] **Step 3: Factor preparation from durable application**

  Add non-virtual entry points to `LocalStore`:

  ```cpp
  PreparedPathRegistrationGroup preparePathRegistrationGroup(
      const ValidPathInfos & infos,
      time_t acceptedAt);

  PreparedRealisationBatch prepareRealisationBatch(
      std::span<const Realisation> realisations);

  AddSignaturesCommand prepareAddSignatures(
      const StorePath & path,
      const std::set<Signature> & signatures);

  void commitPreparedRegistrationCommands(
      std::span<const PreparedRegistrationCommand> commands);
  ```

  Split existing internals into state-aware helpers that can reuse an already-open `SQLiteTxn`. Preparation must:

  - read effective durable bases;
  - perform SHA-256 and CA validation;
  - call `readInvalidDerivation()`, `checkInvariants()`, and `outputsAndOptPaths()` only for still-new `.drv` paths;
  - topologically validate each complete path group;
  - return immutable prepared output maps.

  Durable application must:

  - open one `SQLiteTxn` for the complete span;
  - apply commands in span order;
  - insert/update every path row first, add new derivation mappings, then add references;
  - apply realisations only after their path prerequisites;
  - union explicit signatures;
  - commit once and never call virtual registration methods.

- [ ] **Step 4: Route ordinary LocalStore mutations through the shared machinery**

  Make ordinary `registerValidPaths()`, `registerDrvOutputUnchecked()`, and `addSignatures()` prepare one command and synchronously call `commitPreparedRegistrationCommands()`. Preserve `settings.syncBeforeRegistering` behavior and existing retry behavior at the outer transaction boundary.

- [ ] **Step 5: Pass differential and existing registration tests**

  Run:

  ```bash
  nix develop -c meson compile -C builddir nix-store-tests
  builddir/src/libstore-tests/nix-store-tests --gtest_filter='LocalStoreRegistrationBatch*:*RegisterValidPaths*:*Realisation*'
  ```

  Expected: batching produces the same observable state as sequential ordinary registration.

- [ ] **Step 6: Format, verify, and commit**

  Run:

  ```bash
  nix develop -c treefmt src/libstore/include/nix/store/local-store.hh src/libstore/local-store.cc src/libstore-tests/local-store-registration-batch.cc
  git diff --check
  git add src/libstore/include/nix/store/local-store.hh src/libstore/local-store.cc src/libstore-tests/local-store-registration-batch.cc src/libstore-tests/meson.build
  PRE_COMMIT_ALLOW_NO_CONFIG=1 git commit -m "libstore: share prepared registration transactions"
  ```

## Task 3: Versioned Broker Protocol

**Files:**

- Create: `src/libstore/include/nix/store/registration-broker-protocol.hh`
- Create: `src/libstore/registration-broker-protocol.cc`
- Create: `src/libstore-tests/registration-broker-protocol.cc`
- Modify: `src/libstore/include/nix/store/meson.build`
- Modify: `src/libstore/meson.build`
- Modify: `src/libstore-tests/meson.build`

- [ ] **Step 1: Add failing round-trip and bounds tests**

  Round-trip every request and response through `StringSink`/`StringSource`. Test an invalid protocol version, unknown operation, duplicate request ID on a connection, a frame over 64 MiB, oversized vector/map/string lengths, truncated payload, and trailing payload bytes.

- [ ] **Step 2: Observe the missing protocol failure**

  Run:

  ```bash
  nix develop -c meson compile -C builddir nix-store-tests
  ```

  Expected: compilation fails because the broker protocol types are absent.

- [ ] **Step 3: Implement endpoint, handshake, operations, and framing**

  Define:

  ```cpp
  struct RegistrationBrokerEndpoint
  {
      Path socketPath;
      std::string cookie;
      uint64_t epoch;
  };

  enum class RegistrationBrokerOp : uint64_t {
      Handshake = 1,
      AcceptPathRegistrationGroup,
      AcceptRealisationBatch,
      AddSignatures,
      QueryPendingPathInfo,
      QueryPendingValidity,
      SnapshotPendingPaths,
      SnapshotPendingReferrers,
      QueryPendingValidDerivers,
      QueryPendingDerivationOutputs,
      QueryPendingHashPart,
      QueryPendingRealisation,
      Barrier,
      BeginMaintenance,
      EndMaintenance,
      GetStats,
      Quiesce,
  };

  struct RegistrationBrokerFrame
  {
      uint64_t requestId;
      RegistrationBrokerOp operation;
      std::string payload;
  };

  constexpr uint64_t registrationBrokerProtocolVersion = 1;
  constexpr uint64_t maxRegistrationBrokerFrameSize = 64ULL << 20;
  ```

  The handshake request carries version, store directory, state directory, cookie, and epoch. Encode a length prefix before version/request/op/payload. Reuse `WorkerProto::Serialise` specializations for `ValidPathInfo`, `Realisation`, and store paths. Check all declared lengths before allocation and require payload exhaustion after decoding.

- [ ] **Step 4: Pass protocol tests**

  Run:

  ```bash
  nix develop -c meson compile -C builddir nix-store-tests
  builddir/src/libstore-tests/nix-store-tests --gtest_filter='RegistrationBrokerProtocol*'
  ```

- [ ] **Step 5: Format, verify, and commit**

  Run:

  ```bash
  nix develop -c treefmt src/libstore/include/nix/store/registration-broker-protocol.hh src/libstore/registration-broker-protocol.cc src/libstore-tests/registration-broker-protocol.cc
  git diff --check
  git add src/libstore/include/nix/store/registration-broker-protocol.hh src/libstore/registration-broker-protocol.cc src/libstore-tests/registration-broker-protocol.cc src/libstore/include/nix/store/meson.build src/libstore/meson.build src/libstore-tests/meson.build
  PRE_COMMIT_ALLOW_NO_CONFIG=1 git commit -m "libstore: define registration broker protocol"
  ```

## Task 4: Broker State, Pending Indexes, and Backpressure

**Files:**

- Create: `src/libstore/include/nix/store/registration-broker-state.hh`
- Create: `src/libstore/registration-broker-state.cc`
- Create: `src/libstore-tests/registration-broker-state.cc`
- Modify: `src/libstore/include/nix/store/meson.build`
- Modify: `src/libstore/meson.build`
- Modify: `src/libstore-tests/meson.build`

- [ ] **Step 1: Add failing state-machine tests**

  Use a fake durable reader and no sockets. Cover global monotonic sequences; all pending query shapes; an update accepted while an earlier command touching the same path is selected for flush; prefix commit and contribution eviction; no query gap around commit; reference prerequisites; pending `.drv` output maps; compatible realisation merging; signature union; queue byte bounds; producer wake-up below 75%; barriers; quiescing; and maintenance admission exclusion.

- [ ] **Step 2: Observe the missing state failure**

  Run:

  ```bash
  nix develop -c meson compile -C builddir nix-store-tests
  ```

- [ ] **Step 3: Implement dependency-injected durable admission reads**

  Define:

  ```cpp
  class RegistrationBrokerAdmissionSource
  {
  public:
      virtual std::optional<ValidPathInfo> queryPathInfo(const StorePath &) = 0;
      virtual bool isValidPath(const StorePath &) = 0;
      virtual std::optional<UnkeyedRealisation> queryRealisation(const DrvOutput &) = 0;
      virtual PreparedDerivationOutputs prepareDerivationOutputs(const ValidPathInfo &) = 0;
      virtual ~RegistrationBrokerAdmissionSource() = default;
  };

  struct RegistrationBrokerLimits
  {
      std::chrono::milliseconds flushDelay{100};
      uint64_t flushPaths = 2048;
      uint64_t flushBytes = 16ULL << 20;
      uint64_t transactionPaths = 16384;
      uint64_t transactionBytes = 64ULL << 20;
      uint64_t maxPendingBytes = 256ULL << 20;
  };
  ```

  Durable reads and derivation parsing happen outside the state mutex. Admission snapshots the durable watermark and relevant pending bases, prepares, then retries its final merge if the durable watermark changed. Assign a sequence only after full validation and capacity reservation.

- [ ] **Step 4: Implement ordered queue and materialized indexes**

  Maintain effective indexes for path info, reverse references, valid derivers, derivation static outputs, hash-part candidates, realisations, and signature contributions. Each contribution records its first/latest sequence so `completeFlush()` removes only committed contributions not superseded by a later pending command.

  Expose:

  ```cpp
  BrokerSequence acceptPathRegistrationGroup(
      ValidPathInfos infos,
      RegistrationBrokerAdmissionSource & source);
  BrokerSequence acceptRealisationBatch(
      std::vector<Realisation> realisations,
      RegistrationBrokerAdmissionSource & source);
  BrokerSequence addSignatures(
      StorePath path,
      std::set<Signature> signatures,
      RegistrationBrokerAdmissionSource & source);
  FlushBatch selectFlushBatch(bool force);
  void completeFlush(BrokerSequence through);
  void fail(std::exception_ptr error);
  void barrier(BrokerSequence through);
  ```

  Add pending snapshot/query methods matching every protocol operation. Hash-part lookup returns the lexicographically smallest matching path.

- [ ] **Step 5: Implement bounds, barriers, quiescing, and maintenance state**

  Reject any command over the hard byte limit or IPC frame limit before acceptance. When total pending bytes hit the hard limit, wake the flusher and block only mutation admission; resume producers below 75%. Let queries and barriers continue. Maintenance blocks new admissions, drains active reservations, targets the current accepted watermark, and grants exactly one lease after the queue becomes empty.

- [ ] **Step 6: Pass state tests and a thread sanitizer-friendly stress loop**

  Run:

  ```bash
  nix develop -c meson compile -C builddir nix-store-tests
  builddir/src/libstore-tests/nix-store-tests --gtest_filter='RegistrationBrokerState*' --gtest_repeat=20
  ```

- [ ] **Step 7: Format, verify, and commit**

  Run:

  ```bash
  nix develop -c treefmt src/libstore/include/nix/store/registration-broker-state.hh src/libstore/registration-broker-state.cc src/libstore-tests/registration-broker-state.cc
  git diff --check
  git add src/libstore/include/nix/store/registration-broker-state.hh src/libstore/registration-broker-state.cc src/libstore-tests/registration-broker-state.cc src/libstore/include/nix/store/meson.build src/libstore/meson.build src/libstore-tests/meson.build
  PRE_COMMIT_ALLOW_NO_CONFIG=1 git commit -m "libstore: add registration broker state machine"
  ```

## Task 5: SQLite Reader Pool and Continuous Flusher

**Files:**

- Create: `src/libstore/include/nix/store/registration-broker-database.hh`
- Create: `src/libstore/registration-broker-database.cc`
- Create: `src/libstore-tests/registration-broker-database.cc`
- Modify: `src/libstore/include/nix/store/local-store.hh`
- Modify: `src/libstore/local-store.cc`
- Modify: `src/libstore/include/nix/store/meson.build`
- Modify: `src/libstore/meson.build`
- Modify: `src/libstore-tests/meson.build`

- [ ] **Step 1: Add failing database/flusher tests**

  With temporary store/state directories, verify one writer commits several accepted groups in one transaction; a group is never split; an oversized group is committed alone; selection obeys path and byte soft limits; the oldest-command timer flushes; barriers force a prefix; new commands remain queryable during `SQLITE_BUSY`; exponential retry is capped; and an injected permanent failure makes the broker state fatal.

  Add deterministic gates at:

  ```text
  after admission, before flush selection
  after prefix selection, before SQLite BEGIN
  after SQLite commit, before index eviction
  ```

- [ ] **Step 2: Observe the missing database layer failure**

  Run:

  ```bash
  nix develop -c meson compile -C builddir nix-store-tests
  ```

- [ ] **Step 3: Add explicit internal LocalStore database roles**

  Define a non-user-configurable role:

  ```cpp
  enum class LocalStoreDatabaseAccess {
      Ordinary,
      BrokerClient,
      BrokerReader,
      BrokerWriter,
  };
  ```

  Thread this role through an internal constructor/factory. `Ordinary` keeps existing behavior. `BrokerReader` and `BrokerClient` open SQLite query-only. `BrokerWriter` is the only ordinary metadata writer in broker mode. The role must not be parsed from a URI.

- [ ] **Step 4: Implement the admission reader pool**

  Implement `RegistrationBrokerDatabase : RegistrationBrokerAdmissionSource` with `Pool<LocalStore>` sized by `registration-reader-connections`. Each checkout is a live read-only SQLite connection, not a stale snapshot. Use the writer connection only for `commitPreparedRegistrationCommands()`.

- [ ] **Step 5: Implement the flusher loop and statistics**

  `RegistrationBrokerFlusher` owns one `std::jthread`. It wakes for delay, thresholds, barriers, maintenance, and shutdown; selects the oldest complete prefix; commits outside the state mutex; then advances the durable watermark and evicts contributions. Retry `SQLiteBusy`/`SQLITE_LOCKED` with exponential backoff capped by `registration-retry-max-delay`, retaining the same selected prefix.

  Record accepted commands/path operations, transaction count and sizes, current/max pending bytes, acceptance-to-durability latency, busy retry count/delay, barrier count, maintenance count, watermarks, epoch, and fatal state.

- [ ] **Step 6: Pass database/flusher tests**

  Run:

  ```bash
  nix develop -c meson compile -C builddir nix-store-tests
  builddir/src/libstore-tests/nix-store-tests --gtest_filter='RegistrationBrokerDatabase*:*RegistrationBrokerFlusher*'
  ```

- [ ] **Step 7: Format, verify, and commit**

  Run:

  ```bash
  nix develop -c treefmt src/libstore/include/nix/store/registration-broker-database.hh src/libstore/registration-broker-database.cc src/libstore-tests/registration-broker-database.cc src/libstore/include/nix/store/local-store.hh src/libstore/local-store.cc
  git diff --check
  git add src/libstore/include/nix/store/registration-broker-database.hh src/libstore/registration-broker-database.cc src/libstore-tests/registration-broker-database.cc src/libstore/include/nix/store/local-store.hh src/libstore/local-store.cc src/libstore/include/nix/store/meson.build src/libstore/meson.build src/libstore-tests/meson.build
  PRE_COMMIT_ALLOW_NO_CONFIG=1 git commit -m "libstore: flush broker registrations through one writer"
  ```

## Task 6: Authenticated Unix Broker Server and Client Pool

**Files:**

- Create: `src/libstore/include/nix/store/registration-broker.hh`
- Create: `src/libstore/registration-broker.cc`
- Create: `src/libstore/include/nix/store/registration-broker-client.hh`
- Create: `src/libstore/registration-broker-client.cc`
- Create: `src/libstore-tests/registration-broker.cc`
- Modify: `src/libstore/include/nix/store/meson.build`
- Modify: `src/libstore/meson.build`
- Modify: `src/libstore-tests/meson.build`

- [ ] **Step 1: Add failing end-to-end IPC tests**

  Start an in-process broker on a temporary Unix socket. Test authenticated handshake, wrong cookie, wrong epoch, wrong store/state directory, peer UID rejection where supported, socket directory mode `0700`, socket mode `0600`, CLOEXEC descriptors, one request in flight per connection, cross-client pending visibility, bulk validity, every pending query, barrier, stats, maintenance disconnect, quiesce, malformed frame isolation, and listener shutdown on fatal writer failure.

- [ ] **Step 2: Observe the missing server/client failure**

  Run:

  ```bash
  nix develop -c meson compile -C builddir nix-store-tests
  ```

- [ ] **Step 3: Implement the broker client API**

  Expose:

  ```cpp
  class RegistrationBrokerClient
  {
  public:
      BrokerSequence acceptPathRegistrationGroup(const ValidPathInfos &);
      BrokerSequence acceptRealisationBatch(std::span<const Realisation>);
      BrokerSequence addSignatures(const StorePath &, const std::set<Signature> &);
      std::optional<ValidPathInfo> queryPendingPathInfo(const StorePath &);
      StorePathSet queryPendingValidity(const StorePathSet &);
      PendingPathSnapshot snapshotPendingPaths();
      StorePathSet snapshotPendingReferrers(const StorePath &);
      StorePathSet queryPendingValidDerivers(const StorePath &);
      std::optional<PreparedDerivationOutputs> queryPendingDerivationOutputs(const StorePath &);
      std::optional<StorePath> queryPendingHashPart(std::string_view);
      std::optional<UnkeyedRealisation> queryPendingRealisation(const DrvOutput &);
      void barrier(BrokerSequence);
      MaintenanceToken beginMaintenance(MaintenanceKind);
      void endMaintenance(MaintenanceToken);
      RegistrationBrokerStats getStats();
  };
  ```

  Pool connected sockets per worker. Serialize calls per socket and reconnect only before a request has been sent. A disconnect after sending a mutation is an indeterminate acceptance error and is not retried.

- [ ] **Step 4: Implement the broker server**

  `RegistrationBrokerServer` owns the listener, state, database, flusher, GC protection, handler threads, and quiesce state. Validate peer credentials with `SO_PEERCRED` on Linux and the platform-equivalent credential API where already available. Validate cookie/epoch/directories during the first frame. Dispatch one frame at a time and translate Nix exceptions into structured error responses.

- [ ] **Step 5: Pass IPC tests**

  Run:

  ```bash
  nix develop -c meson compile -C builddir nix-store-tests
  builddir/src/libstore-tests/nix-store-tests --gtest_filter='RegistrationBrokerIPC*'
  ```

- [ ] **Step 6: Format, verify, and commit**

  Run:

  ```bash
  nix develop -c treefmt src/libstore/include/nix/store/registration-broker.hh src/libstore/registration-broker.cc src/libstore/include/nix/store/registration-broker-client.hh src/libstore/registration-broker-client.cc src/libstore-tests/registration-broker.cc
  git diff --check
  git add src/libstore/include/nix/store/registration-broker.hh src/libstore/registration-broker.cc src/libstore/include/nix/store/registration-broker-client.hh src/libstore/registration-broker-client.cc src/libstore-tests/registration-broker.cc src/libstore/include/nix/store/meson.build src/libstore/meson.build src/libstore-tests/meson.build
  PRE_COMMIT_ALLOW_NO_CONFIG=1 git commit -m "libstore: serve registration broker over unix IPC"
  ```

## Task 7: `local-writeback` Store, CA Mutations, and Pending Reads

**Files:**

- Create: `src/libstore/include/nix/store/write-back-local-store.hh`
- Create: `src/libstore/write-back-local-store.cc`
- Create: `src/libstore-tests/write-back-local-store.cc`
- Modify: `src/libutil/include/nix/util/experimental-features.hh`
- Modify: `src/libutil/experimental-features.cc`
- Modify: `src/libstore/include/nix/store/meson.build`
- Modify: `src/libstore/meson.build`
- Modify: `src/libstore-tests/meson.build`
- Create: `src/libstore/write-back-local-store.md`

- [ ] **Step 1: Add failing store registration and direct-open tests**

  Test that `local-writeback://` requires `experimental-features = write-back-store`, that a user-created configuration without a private endpoint fails with an actionable daemon-only error, and that a daemon-injected endpoint opens successfully. Assert the documented defaults for all tuning settings.

- [ ] **Step 2: Add failing CA and cross-client pending tests**

  With the writer paused before SQLite `BEGIN`, use client A to exercise `addToStoreFromDump()` for Text, flat, and recursive CA content. Confirm it returns before durability. Use client B to query the complete pending `ValidPathInfo`, including `ca`, NAR hash/size, references, signatures, and registration time.

  Register a Text-CA `.drv` that references a still-pending staged source, query its static output mapping from client B, register/query its realisation, and add/query signatures. Confirm SQLite does not contain the rows until the pause is released.

- [ ] **Step 3: Observe the missing store failure**

  Run:

  ```bash
  nix develop -c meson compile -C builddir nix-store-tests
  ```

- [ ] **Step 4: Add the experimental feature and config**

  Append `WriteBackStore` to `ExperimentalFeature`, update `numXpFeatures`, and add its generated-manual description to `xpFeatureDetails`. Define `WriteBackLocalStoreConfig : LocalStoreConfig` with scheme `local-writeback` and the eight settings from the approved design. Store `std::optional<RegistrationBrokerEndpoint>` as a private injected field, not a parsed setting. Return the detailed store documentation by including `src/libstore/write-back-local-store.md` from `WriteBackLocalStoreConfig::doc()`, following `LocalOverlayStoreConfig::doc()`.

- [ ] **Step 5: Implement brokered mutations**

  `WriteBackLocalStore : LocalStore` composes `WriteBackRegistrationSupport`. Override `registerValidPaths()`, `registerDrvOutputUnchecked()`, and `addSignatures()` to submit to the broker outside a maintenance scope. Leave filesystem writing/canonicalization/optimization in inherited `addToStoreFromDump()` so only its final virtual registration becomes asynchronous.

  Inside a re-entrant `MaintenanceWriteScope`, route mutations to the non-virtual prepared durable API instead of IPC.

- [ ] **Step 6: Implement the complete pending-aware query surface**

  Disable the process-local path-info cache. Override or factor the following reads:

  - validity and bulk validity: SQLite, pending broker snapshot, SQLite recheck;
  - path info: pending effective value, then SQLite;
  - all valid paths: pending/SQLite set union;
  - referrers: pending/SQLite set union;
  - valid derivers and set-valued derivation queries: pending/SQLite union;
  - exact static derivation output map: pending takes precedence;
  - hash-part lookup: combine pending and durable candidates, choose lexicographically smallest;
  - realisation: pending effective value, then SQLite.

  Ensure the worker protocol `AddToStore` handler's immediate `queryPathInfo(path)` is satisfied from broker state before returning `ValidPathInfo` to the caller.

- [ ] **Step 7: Pass local-writeback CA tests and ordinary LocalStore regressions**

  Run:

  ```bash
  nix develop -c meson compile -C builddir nix-store-tests
  builddir/src/libstore-tests/nix-store-tests --gtest_filter='WriteBackLocalStore*:*LocalStoreRegistrationBatch*'
  ```

- [ ] **Step 8: Format, verify, and commit**

  Run:

  ```bash
  nix develop -c treefmt src/libstore/include/nix/store/write-back-local-store.hh src/libstore/write-back-local-store.cc src/libstore/write-back-local-store.md src/libstore-tests/write-back-local-store.cc src/libutil/include/nix/util/experimental-features.hh src/libutil/experimental-features.cc
  git diff --check
  git add src/libstore/include/nix/store/write-back-local-store.hh src/libstore/write-back-local-store.cc src/libstore/write-back-local-store.md src/libstore-tests/write-back-local-store.cc src/libutil/include/nix/util/experimental-features.hh src/libutil/experimental-features.cc src/libstore/include/nix/store/meson.build src/libstore/meson.build src/libstore-tests/meson.build
  PRE_COMMIT_ALLOW_NO_CONFIG=1 git commit -m "libstore: add CA-aware local write-back store"
  ```

## Task 8: Exclusive Mode Lock, GC Protection, and Maintenance Leases

**Files:**

- Modify: `src/libstore/include/nix/store/local-store.hh`
- Modify: `src/libstore/local-store.cc`
- Modify: `src/libstore/include/nix/store/registration-broker-state.hh`
- Modify: `src/libstore/registration-broker-state.cc`
- Modify: `src/libstore/include/nix/store/registration-broker.hh`
- Modify: `src/libstore/registration-broker.cc`
- Modify: `src/libstore/include/nix/store/write-back-local-store.hh`
- Modify: `src/libstore/write-back-local-store.cc`
- Create: `src/libstore-tests/write-back-maintenance.cc`
- Modify: `src/libstore-tests/meson.build`

- [ ] **Step 1: Add failing exclusion and GC tests**

  Verify an ordinary `LocalStore` holds `<state-dir>/db/write-back-mode.lock` shared for its lifetime, the broker supervisor role requires it exclusively, a second broker cannot start, and an ordinary local store cannot open during the write-back epoch.

  Pause the writer after admission. Start GC and confirm it cannot acquire exclusive `gc.lock` or delete the accepted path. Release the writer, wait for durability/index cleanup, then confirm GC proceeds.

- [ ] **Step 2: Add failing maintenance tests**

  For `collectGarbage()`, explicit invalidation/deletion, every `verifyStore()` mode, `vacuumDB()`, and build-trace deletion, verify:

  - new admissions block;
  - active admission reservations finish;
  - the accepted watermark becomes durable;
  - broker shared GC protection is released;
  - only the lease holder can temporarily disable SQLite query-only;
  - nested repair registration is synchronous and re-entrant;
  - admissions resume after lease release;
  - loss of the maintenance connection makes the epoch fatal.

- [ ] **Step 3: Implement the mode lock and private roles**

  Use `openLockFile()` and `lockFile()` on the explicit mode-lock path. `LocalStoreDatabaseAccess::Ordinary` takes `ltRead`; the daemon supervisor capability takes `ltWrite`; broker client/reader/writer roles rely on the already-held supervisor lock and do not reacquire it. Resolve the exact state directory before locking and keep the lock descriptor alive for the owning lifetime.

- [ ] **Step 4: Implement shared GC protection**

  Acquire existing `gc.lock` in `ltRead` before the first admission reservation can publish. Keep it while reservations or pending/indexed work exist. Release it only after queue empty, durable watermark advancement, index cleanup, and reservation count zero.

- [ ] **Step 5: Implement maintenance lease and scope**

  Define:

  ```cpp
  enum class MaintenanceKind {
      GarbageCollection,
      Invalidate,
      Verify,
      Vacuum,
      DeleteBuildTraces,
  };

  struct MaintenanceToken
  {
      uint64_t epoch;
      uint64_t id;
  };
  ```

  Add a thread-local/re-entrant `MaintenanceWriteScope` in `WriteBackRegistrationSupport`. The outer scope requests a lease, waits for the broker to drain, enables writes on the worker connection, invokes existing durable logic, restores query-only, and releases the token. Nested scopes increment depth and never contact the broker.

- [ ] **Step 6: Pass maintenance tests**

  Run:

  ```bash
  nix develop -c meson compile -C builddir nix-store-tests
  builddir/src/libstore-tests/nix-store-tests --gtest_filter='WriteBackModeLock*:*WriteBackGC*:*WriteBackMaintenance*'
  ```

- [ ] **Step 7: Format, verify, and commit**

  Run:

  ```bash
  nix develop -c treefmt src/libstore/include/nix/store/local-store.hh src/libstore/local-store.cc src/libstore/include/nix/store/registration-broker-state.hh src/libstore/registration-broker-state.cc src/libstore/include/nix/store/registration-broker.hh src/libstore/registration-broker.cc src/libstore/include/nix/store/write-back-local-store.hh src/libstore/write-back-local-store.cc src/libstore-tests/write-back-maintenance.cc
  git diff --check
  git add src/libstore/include/nix/store/local-store.hh src/libstore/local-store.cc src/libstore/include/nix/store/registration-broker-state.hh src/libstore/registration-broker-state.cc src/libstore/include/nix/store/registration-broker.hh src/libstore/registration-broker.cc src/libstore/include/nix/store/write-back-local-store.hh src/libstore/write-back-local-store.cc src/libstore-tests/write-back-maintenance.cc src/libstore-tests/meson.build
  PRE_COMMIT_ALLOW_NO_CONFIG=1 git commit -m "libstore: protect write-back epochs and maintenance"
  ```

## Task 9: Daemon Broker Supervision for Socket and Stdio Modes

**Files:**

- Create: `src/nix/unix/registration-broker-supervisor.hh`
- Create: `src/nix/unix/registration-broker-supervisor.cc`
- Modify: `src/nix/unix/daemon.cc`
- Modify: `src/nix/meson.build`
- Create: `tests/functional/write-back-store.sh`
- Modify: `tests/functional/meson.build`

- [ ] **Step 1: Add a failing functional smoke test**

  Register `write-back-store.sh` in the functional suite. Start a socket-mode daemon configured with `local-writeback`, add Text CA content through the daemon, query it in a second client, stop normally, restart with ordinary local access, and confirm the path is durable. Repeat the add/query flow through `nix daemon --stdio`.

- [ ] **Step 2: Run the test and confirm startup fails**

  Run:

  ```bash
  nix develop -c meson test -C builddir functional-write-back-store --print-errorlogs
  ```

  Expected: the daemon cannot yet inject or supervise a broker endpoint.

- [ ] **Step 3: Implement pre-thread startup and endpoint injection**

  `RegistrationBrokerSupervisor` must:

  - detect `WriteBackLocalStoreConfig` in `runDaemon()` before daemon threads exist;
  - resolve store/state directories and take the exclusive mode lock;
  - generate a cryptographically random cookie and 64-bit nonzero epoch;
  - create readiness and fatal-status pipes with CLOEXEC discipline;
  - fork the broker child;
  - wait for the child to bind its private socket and report ready;
  - inject `RegistrationBrokerEndpoint` into the already parsed config;
  - close supervisor-only descriptors in daemon workers.

  Do this before `daemonLoop()` accepts socket clients and before stdio opens its store.

- [ ] **Step 4: Implement fail-stop supervision and shutdown**

  Teach the daemon's existing SIGCHLD/self-pipe path to recognize the broker PID separately from worker PIDs. Unexpected broker exit closes the listener, terminates tracked workers, and exits nonzero. Normal shutdown stops acceptance, asks the broker to quiesce/flush, waits for it, then releases the mode lock. A forced broker kill terminates the daemon epoch without attempting to reconnect old workers.

- [ ] **Step 5: Pass socket and stdio smoke tests**

  Run:

  ```bash
  nix develop -c meson compile -C builddir nix
  nix develop -c meson test -C builddir functional-write-back-store --print-errorlogs
  ```

- [ ] **Step 6: Format, verify, and commit**

  Run:

  ```bash
  nix develop -c treefmt src/nix/unix/registration-broker-supervisor.hh src/nix/unix/registration-broker-supervisor.cc src/nix/unix/daemon.cc tests/functional/write-back-store.sh
  git diff --check
  git add src/nix/unix/registration-broker-supervisor.hh src/nix/unix/registration-broker-supervisor.cc src/nix/unix/daemon.cc src/nix/meson.build tests/functional/write-back-store.sh tests/functional/meson.build
  PRE_COMMIT_ALLOW_NO_CONFIG=1 git commit -m "nix-daemon: supervise local write-back broker"
  ```

## Task 10: CA Build, Contention, GC, and Crash Functional Coverage

**Files:**

- Modify: `tests/functional/write-back-store.sh`
- Create: `tests/functional/write-back-store.nix`

- [ ] **Step 1: Add a pre-durability CA build scenario**

  Hold SQLite's external write lock before submitting metadata so the flusher cannot commit. Through daemon client A, stage multiple Text CA files and register a Text-CA `.drv` referencing them. Through client B, query the `.drv`, its references, static outputs, and realisation, then build it while the write lock remains held. Assert the build succeeds and the broker barrier counter does not advance.

- [ ] **Step 2: Add contention and cross-worker assertions**

  Hold SQLite's external write lock from a separate process. Assert `AddToStore` acknowledgement and a second worker's `queryPathInfo()` both finish within the test timeout while SQLite remains locked. Release the lock, call a broker barrier through the private fixture, and verify durability.

- [ ] **Step 3: Add GC, maintenance, and crash assertions**

  Verify GC waits while an accepted path is pending. Verify normal daemon shutdown flushes all accepted sequences. Force-kill the broker with a known pending suffix; assert the daemon and clients fail, restart the full epoch, run SQLite integrity checks, and show only the durable prefix is registered while unregistered filesystem objects are collectable.

- [ ] **Step 4: Pass the complete write-back functional test**

  Run:

  ```bash
  nix develop -c meson test -C builddir functional-write-back-store --print-errorlogs
  ```

- [ ] **Step 5: Run ordinary local-store regression tests**

  Run:

  ```bash
  nix develop -c meson test -C builddir functional-add-to-store functional-gc functional-repair functional-ca --print-errorlogs
  ```

- [ ] **Step 6: Format, verify, and commit**

  Run:

  ```bash
  nix develop -c treefmt tests/functional/write-back-store.sh tests/functional/write-back-store.nix
  git diff --check
  git add tests/functional/write-back-store.sh tests/functional/write-back-store.nix
  PRE_COMMIT_ALLOW_NO_CONFIG=1 git commit -m "tests: cover write-back CA builds and failure semantics"
  ```

## Task 11: Coalescing Performance and Exact Shinobi Validation

**Files:**

- Create: `tests/functional/write-back-store-perf.sh`
- Modify: `tests/functional/meson.build`
- Modify: `src/libstore/write-back-local-store.md`
- Reference without modifying: `/home/jaen/Projects/nix/shinobi/bench/tramp-vs-coord/harness/real-rocksdb-coord.sh`
- Reference without modifying: `/home/jaen/Projects/nix/shinobi/crates/nix-ninja/src/jit.rs`

- [ ] **Step 1: Add the 32-client coalescing test**

  Run 32 concurrent daemon clients, each adding enough unique Text CA files to exceed one flush threshold in aggregate. Capture `GetStats` before and after. Require:

  ```text
  committed_transactions <= ceil(accepted_registration_commands * 0.10)
  ```

  Also record median and p95 `AddToStore` acknowledgement latency with and without an external SQLite write lock. Treat latency as diagnostic; the transaction-reduction threshold is the hard assertion.

- [ ] **Step 2: Run and tune only documented settings**

  Run:

  ```bash
  nix develop -c meson test -C builddir functional-write-back-store-perf --print-errorlogs
  ```

  Tune `registration-flush-delay`, `registration-flush-paths`, and transaction soft limits only if needed. Do not weaken the 90% coalescing requirement or insert a first-build durability barrier.

- [ ] **Step 3: Build the prototype binaries**

  Run:

  ```bash
  nix develop -c meson compile -C builddir nix nix-daemon nix-store-tests
  ```

- [ ] **Step 4: Run the exact Shinobi workload through the write-back daemon**

  Copy the command structure from `real-rocksdb-coord.sh` into a temporary harness under `/tmp`, substituting this worktree's `builddir` binaries and a temporary `local-writeback` store. Preserve `JIT_STAGE_SOURCES=1` so execution reaches `crates/nix-ninja/src/jit.rs::stage_file()` and its `add_ca_to_store()` call used from around line 4420. Do not modify the Shinobi checkout.

  Assert:

  - the requested Shinobi build output is correct;
  - staged Text CA sources return before individual commits;
  - `.drv` paths can reference still-pending staged paths;
  - the build consumes pending derivation metadata and realisations;
  - broker stats report more than one accepted path operation per committed transaction.

- [ ] **Step 5: Document prototype operation and limitations**

  Add the daemon invocation, tuning settings, acceptance-versus-durability semantics, fail-stop epoch behavior, direct-open prohibition, mode-lock behavior, maintenance behavior, and the absence of overlay/public epoch support to `src/libstore/write-back-local-store.md`.

- [ ] **Step 6: Run focused and full verification**

  Run:

  ```bash
  nix develop -c meson compile -C builddir
  builddir/src/libstore-tests/nix-store-tests --gtest_filter='RegistrationCommand*:*LocalStoreRegistrationBatch*:*RegistrationBroker*:*WriteBack*'
  nix develop -c meson test -C builddir functional-write-back-store functional-write-back-store-perf --print-errorlogs
  nix develop -c meson test -C builddir --suite unit --print-errorlogs
  git diff --check
  git status --short
  ```

- [ ] **Step 7: Commit performance coverage and documentation**

  Run:

  ```bash
  git add tests/functional/write-back-store-perf.sh tests/functional/meson.build src/libstore/write-back-local-store.md
  PRE_COMMIT_ALLOW_NO_CONFIG=1 git commit -m "tests: validate write-back broker under Shinobi load"
  ```

## Completion Checklist

- [ ] `local-writeback` works through socket-mode and stdio daemons and cannot be opened directly.
- [ ] Text, flat, recursive, and derivation CA registrations preserve complete metadata.
- [ ] The exact Shinobi `stage_file()`/`add_ca_to_store()` path succeeds.
- [ ] Cross-worker path, reference, derivation-output, hash-part, and realisation queries see accepted state before commit.
- [ ] A build consumes a pending `.drv` and realisation without a durability barrier.
- [ ] Registrations remain accepted/queryable while an external SQLite writer holds the lock.
- [ ] GC and destructive maintenance cannot race pending work.
- [ ] Broker death terminates the complete daemon epoch and SQLite retains a valid durable prefix.
- [ ] The 32-client burst reduces registration transaction count by at least 90%.
- [ ] Ordinary local-store unit and functional regressions pass.
- [ ] Overlay support and public `RemoteStore` epoch negotiation remain explicitly deferred.
