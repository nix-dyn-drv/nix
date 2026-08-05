# Task 4 Report: Broker State, Pending Indexes, and Backpressure

## Status

Complete. Commit: `83fe20b1ee2a5fe667a7272ab617b96ce6f1b341`
(`libstore: add registration broker state machine`).

The commit contains only the six files named by the task brief. The pre-existing
untracked design document was not staged or modified.

## Implemented

- Added the dependency-injected `RegistrationBrokerAdmissionSource`, broker
  limits, flush batches, and the daemon-wide `RegistrationBrokerState`.
- Added one mutex-protected ordered queue with globally monotonic sequence
  assignment after validation and capacity reservation.
- Added versioned pending indexes for effective path information, reverse
  references, valid derivers, derivation outputs, hash-part candidates,
  realisations, and signature unions. Prefix completion removes only the exact
  committed contributions, retaining later effects on the same keys.
- Kept durable reads, derivation preparation, and content-address validation
  outside the state mutex. Admission re-merges under the mutex and retries when
  the durable flush watermark changes.
- Added command and pending-memory bounds, transaction selection bounds,
  flusher wakeups, hard-cap mutation backpressure, and strict below-75% producer
  resumption. Queries and barriers remain live while producers are blocked.
- Added flush barriers, quiescing/failure wakeups, serialized maintenance
  leases, reservation draining, and queue draining.
- Added Meson source/header/test registration and 18 state-machine tests,
  including a parallel producer/flusher stress case.

## Review fixes and invariants

- Insert-only content-address validation uses the same store-path derivation as
  `ValidPathInfo::isContentAddressed`. Text, Flat, and NixArchive positive forms
  are covered. Git uses the same implementation path but remains subject to
  Nix's existing `git-hashing` experimental-feature gate; there is no
  broker-specific unsupported CA form. Malformed Text shapes avoid assertions.
- Both content-address validation errors and derivation-preparation errors are
  captured during outside-lock preparation, then applied only if the final
  under-lock re-merge still classifies the path as an Insert. Concurrent inserts
  that turn the command into an Update correctly discard those insert-only
  errors.
- `publish()` has strong state-level exception safety: it records the proposed
  sequence locally, rolls back that exact sequence from every index if any index
  insertion or queue insertion throws, and advances `lastAccepted`, pending byte
  totals, and pending path totals only after queue insertion succeeds. This
  prevents orphaned index contributions or sequence gaps on allocation failure.
- The required admission method signatures are preserved. Additional overloads
  accept the transport-observed encoded frame-body size. A certified size over
  `maxRegistrationBrokerFrameSize` is rejected before durable reads, capacity
  reservation, or sequence assignment; the exact maximum is accepted. Calls
  without a transport measurement use a conservative saturating estimate.
- Independent final review reported no remaining Critical or Important issues.

## TDD evidence

Initial RED command:

```text
nix develop -c meson compile -C builddir nix-store-tests
../src/libstore/meson.build:258:10: ERROR: File registration-broker-state.cc does not exist.
```

Additional regressions were observed red before their fixes:

- A false new content-address claim was accepted and consumed a sequence.
- A delayed invalid derivation preparation escaped even after a concurrent
  admission made the final operation an Update.
- A throwing Flat CA validation escaped before a concurrent admission made the
  final operation an Update.

Final verification:

```text
nix develop -c meson compile -C builddir nix-store-tests
# exit 0

builddir/src/libstore-tests/nix-store-tests \
  --gtest_filter='RegistrationBrokerState*' --gtest_repeat=20
# 18 tests x 20 iterations: 360/360 passed

nix develop -c meson test -C builddir nix-store-tests --print-errorlogs
# 1/1 target passed; 781 tests from 86 suites passed

git diff --check
# clean
```

The task's exact `nix develop -c treefmt ...` command could not run because
`treefmt` was not present in the development shell (`exec: treefmt: not found`).
The three new C++ files were formatted with the shell's `clang-format`, then
rebuilt and retested as above.

## Scope and follow-up

This task intentionally contains no socket/process orchestration, SQLite write,
or Store URI integration. The later IPC integration must pass
`frame.payload.size() + 3 * sizeof(uint64_t)` (the transport-observed encoded
frame body size) to the certified-size admission overloads. Git content-address
insertions continue to require the existing `git-hashing` feature when used.

---

## External review fix round 1/5

### Status and commit

Both Important findings were fixed in the separate commit
`2c8faa3801ab742c7473eddf2ea817976ead1018`
(`libstore: fix registration broker bounds`). The deferred Minor maintenance
test observation was intentionally left unchanged.

### Files changed

- `src/libstore/include/nix/store/registration-broker-protocol.hh`
- `src/libstore/registration-broker-protocol.cc`
- `src/libstore/include/nix/store/registration-broker-state.hh`
- `src/libstore/registration-broker-state.cc`
- `src/libstore-tests/registration-broker-state.cc`

### RED evidence

Two regressions were added before production changes and run twice:

```text
builddir/src/libstore-tests/nix-store-tests \
  --gtest_filter='RegistrationBrokerState.fallback_frame_measurement_matches_real_encoder_for_high_cardinality_commands:RegistrationBrokerState.accumulated_payloads_fit_within_the_reported_pending_memory_bound' \
  --gtest_repeat=2
```

Result: exit 1, 0/4 passed.

- The real protocol encoder rejected a 512-signature frame just over 64 MiB,
  while the fallback state admission accepted the same logical command and
  assigned sequence 1.
- With twelve accumulated realisation commands carrying 4 MiB signature
  payloads, resident growth was 167,555,072 bytes and 167,538,688 bytes across
  the two repetitions, exceeding `pendingBytes + 8 MiB` (142,609,960 bytes).
  This made the otherwise private duplicate retention observable as an actual
  resident-memory bound violation rather than asserting only on the logical
  counter.

### Design and implementation

The protocol encoder now factors mutation payload serialization into shared
group, batch, and signature-field writers. A bounded `Sink` runs those exact
writers while counting bytes for the protocol version, request ID, operation,
collections, values, string length words, and padding. It returns
`maxRegistrationBrokerFrameSize + 1` as soon as the encoded body crosses the
limit. This avoids constructing a second attacker-sized encoded frame; only
the serializers' individual field temporaries are created.

The required no-measurement state admission signatures remain intact. They use
the counting encoder with the state's store directory before any sequence is
assigned. The pre-existing certified-size overloads still bypass remeasurement
and use the transport-observed body size supplied by Task 6. An additional
constructor accepts a non-default store directory while preserving the original
constructor and its `/nix/store` default.

The near-boundary high-cardinality test compares the counting result directly
with `frame.payload.size() + 3 * sizeof(uint64_t)` from the real encoder. It
accepts the body below the exact limit and reports/rejects the body above it.

For resident queue state, `publish()` still uses the transient path and
realisation effect maps to atomically populate every versioned index. It then
clears both maps before queue insertion, leaving only the prepared command and
queue metadata in the ordered queue. If queue insertion throws, the existing
exact-sequence rollback still removes every just-published index contribution;
watermarks and counters still advance only after successful insertion.

The accumulated-payload regression uses procfs RSS after `malloc_trim(0)` on
Linux/glibc and permits 8 MiB of allocator/process noise. It is skipped where
that measurement is unavailable. After dropping transient maps, retained growth
fits within the reported pending-byte bound.

### GREEN and verification evidence

```text
nix develop -c meson compile -C builddir nix-store-tests
# exit 0

builddir/src/libstore-tests/nix-store-tests \
  --gtest_filter='RegistrationBrokerState*' --gtest_repeat=20
# 20 tests x 20 iterations: 400/400 passed

nix develop -c meson test -C builddir nix-store-tests --print-errorlogs
# 1/1 target passed; 783 tests from 86 suites passed

git diff --check
# clean
```

### Self-review

- The counting and allocating encoders share the same field writers, so
  collection/string overhead cannot drift between them without the direct
  equality assertion failing.
- The counter includes the 24-byte frame body header but excludes the outer
  eight-byte length prefix, matching `readRegistrationBrokerFrame()`.
- Oversized no-measurement commands fail before admission reservation or
  sequence assignment; certified-size calls retain their early rejection path.
- Clearing transient effects occurs only after all index copies exist and
  before queue insertion. Rollback remains valid because it erases by the local
  proposed sequence rather than consulting the cleared maps.
- Queue selection, prefix completion, pending indexes, and backpressure behavior
  remained covered by the 20-repeat state suite. The complete libstore suite
  also passed.

### Concerns

- The RSS assertion is intentionally Linux/glibc-specific and skips elsewhere;
  the structural fix itself is platform-independent.
- The counting sink avoids a full-frame allocation, but existing field
  serializers can still allocate their normal per-field temporary (for example,
  a Base64 signature string).

---

## External review fix round 2/5

### Finding and RED evidence

The realisation fallback measurement covered only the transport input. It
serialized an empty prerequisite map even though state preparation later adds
one `pathPrerequisites` entry for every realisation whose output is still a
pending path. Consequently, an input just below 64 MiB could become an
oversized immutable broker command and still receive a sequence.

A regression was added before production changes. It constructs 4,096 unique
realisations with a 49,700,000-byte signature payload and one pending output
path. The allocating encoder and input counter agree that the transport input
fits below 64 MiB; after adding the 4,096 generated prerequisite entries, the
allocating encoder rejects the prepared command.

```text
builddir/src/libstore-tests/nix-store-tests \
  --gtest_filter='RegistrationBrokerState.fallback_frame_bound_includes_generated_realisation_prerequisites'
# exit 1; 0/1 passed
```

The failing assertions showed that the no-measurement admission assigned
sequence 2 and threw no exception, while the expected result was rejection with
`lastAcceptedSequence` unchanged at 1.

### Implementation

The protocol now provides exact counting overloads for immutable
`PreparedPathRegistrationGroup` and `PreparedRealisationBatch` commands. These
overloads call the same `writeGroup()` and `writeBatch()` functions as the
allocating encoder, so realisation prerequisites, effective path metadata,
dispositions, static outputs, estimated-byte fields, and all wire overhead are
included.

State admission still validates the raw transport input before starting an
admission. When the transport supplies a certified frame-body size, that value
continues to replace only this early input measurement. After merging and
constructing the immutable path or realisation command, state independently
counts the exact prepared command and applies the 64 MiB limit regardless of
transport certification.

Prepared-command counting runs after releasing the state mutex. On reacquiring
the mutex, admission compares both the flush watermark and a preparation
watermark (`lastAccepted`); any intervening publication or flush restarts
preparation before capacity reservation. Sequence allocation and publication
therefore remain after successful validation of the current immutable command.
The round-1 effect-map retention fix was not changed.

### Parity and boundary coverage

- Path registration input and prepared-group counters are compared directly
  with the allocating encoder.
- The existing high-cardinality signature cases compare the signature counter
  with the allocating encoder below the boundary and compare rejection above
  it.
- The new realisation case compares the transport-input counter with the
  allocating encoder, then compares the oversized prepared-batch counter with
  allocating-encoder rejection after prerequisite generation.
- Both no-measurement admission and admission with a certified, in-bound input
  size reject the oversized prepared batch without assigning a sequence.

### GREEN and verification evidence

```text
nix develop -c meson compile -C builddir nix-store-tests
# exit 0

builddir/src/libstore-tests/nix-store-tests \
  --gtest_filter='RegistrationBrokerState.fallback_frame_measurement_matches_real_encoder_for_high_cardinality_commands:RegistrationBrokerState.fallback_frame_bound_includes_generated_realisation_prerequisites'
# 2/2 passed

builddir/src/libstore-tests/nix-store-tests \
  --gtest_filter='RegistrationBrokerState*' --gtest_repeat=20
# 21 tests x 20 iterations: 420/420 passed

nix develop -c meson test -C builddir nix-store-tests --print-errorlogs
# 1/1 target passed; 784 tests from 86 suites passed

git diff --check
# clean
```

### Self-review and concerns

- Input validation and immutable-command validation are deliberately separate;
  a certified input cannot bypass broker-generated growth.
- Prepared-command serialization is exact but bounded and does not allocate a
  complete second frame. It can still incur normal per-field serializer work.
- Releasing the mutex for counting avoids blocking pending queries and other
  admissions on a near-limit serialization. Heavy concurrent mutation may
  cause conservative retries, but the watermark check prevents publishing a
  command prepared against stale pending state.
- No known correctness concerns remain from this finding.
