# Pooled submitted-output socket external builder

**Date:** 2026-08-07
**Status:** Approved for implementation
**Nix branch:** `slim-on-master`
**Shinobi branch:** `feat/extb-workers`

## Summary

Extend the socket-native external-builder prototype with the two pieces retained
by the earlier internal persistent-builder experiment but absent from
`external-build-v1`:

1. reuse one daemon-to-executor control connection for many independent builds;
2. allow eligible single-output CA derivations to import and submit their output
   through their existing `builder-rpc-v0` restricted-store socket.

Every edge remains an independent derivation and completes independently. This
experiment does not fuse execution into multi-output derivations and does not
introduce a whole-DAG coordinator. Its purpose is to determine whether control
connection setup and ordinary scratch-output finalisation explain a material
part of Chromium cold-build overhead.

This is a performance-reconnaissance MVP, not a stable or upstream-ready
protocol.

## Context

The current socket executor already removes the per-edge `nn-forward` process
and keeps `nix-ninja exec-serve` resident. It nevertheless opens a new control
connection, performs a `Hello` handshake, and creates a service-side connection
thread for every edge. A successful edge writes a Nix-provided scratch output;
Nix then scans, hashes, finalises, and registers it through the ordinary
`registerOutputs()` path.

The old in-daemon persistent-builder pool used one retained control connection
and request-specific lifecycle descriptors. Its `submit-v1` mode also ran
single-output CA builders with `builder-rpc-v0`: the builder imported an output
with `AddToStoreScanning`, associated it with its goal using `SubmitOutput`, and
Nix completed the goal through `checkSubmittedOutputs()`.

The old pool did **not** eliminate per-edge `DerivationGoal`s or temporary
directories. The current experiment restores its missing transport and output
paths while retaining the externally managed socket service.

The immediately preceding current-ready batching experiment is not reused. On
the 1,280-edge Chromium `libbase` cone it reduced Nix dispatches but regressed
cold wall time from 54.20 seconds to 92.08 seconds because multi-output batches
delay dependency unlocking. Both new modes preserve per-edge completion.

## Goals

- Preserve one derivation, one CA identity, and one completion event per edge.
- Reuse one external-builder control connection across concurrent builds.
- Reuse the existing per-goal `builder-rpc-v0` restricted-store socket for CA
  import and output submission.
- Keep PTY logs, cancellation, and failure ownership request-local.
- Keep the ordinary `external-build-v1` path available as the A/B baseline.
- Instrument connection and submitted-output phases precisely enough to explain
  the result.
- Validate correctness and performance on fresh EXT4 stores before another full
  Chromium build.

## Non-goals

- Production protocol compatibility or general third-party builder support.
- Nix launching, supervising, or restarting the executor service.
- Sandboxed or build-user execution.
- Multiple submitted outputs, non-CA outputs, fixed-output special cases, or
  builders other than Shinobi native JIT edges.
- Reusing one restricted-store daemon across goals. `builder-rpc-v0` remains
  per-goal in this experiment.
- Removing the per-edge `DerivationGoal` or making Shinobi authoritative for the
  whole DAG.
- Ready batching, depth chunking, or chain coalescing in the benchmark cells.

## Protocol mode

Add the explicitly configured prototype protocol name `external-build-v2`.
Version 2 reuses the existing bounded `PersistentBuilderMessage` encoding and
message variants; it changes connection and request semantics rather than the
packet envelope.

The service sends one `Hello` after connection acceptance:

```text
protocol = external-build-v2
executionModel = threaded-submit
maxParallelRequests = positive service limit
```

Nix may then send multiple `Build` messages on that control connection. Each
message still carries exactly two descriptors:

1. the build PTY slave;
2. the service end of a request-specific lifecycle `SOCK_SEQPACKET` pair.

The service replies with matching `Accepted` or `Error` on the control
connection. Completion and cancellation continue over the request-specific
lifecycle socket, so long-running builds do not serialize behind the control
connection.

`PersistentBuildRequest.outputName` selects output handling:

- empty: ordinary external-builder scratch-output semantics;
- `out`: submitted-output semantics for one recursive SHA-256 CA output.

Any other value is rejected. This intentionally reuses a field already present
in the restored persistent-builder protocol. Version 1 continues to require an
empty output name and one request per connection.

## Nix connection pool

Add a `SocketExternalBuilderPool` owned by `Worker`, matching the lifetime and
ownership of the earlier `PersistentBuilderPool`. The pool is passed to external
derivation builders created by that worker and is keyed by configured socket
path and protocol.

For `external-build-v2`, the pool:

1. connects lazily;
2. validates one `Hello`;
3. assigns a monotonically increasing nonzero request ID;
4. serializes only `Build` send plus `Accepted`/`Error` receive;
5. returns a `SocketExternalBuild` holding the independent lifecycle FD;
6. retains one active-request token until that lifecycle reaches a terminal
   completion or cancellation;
7. keeps the control connection for the next request.

The short control exchange is mutex-protected even if the current worker mostly
enters it serially. Build execution and completion never hold that mutex.

On a connection, handshake, send, or reply error, the pool discards the control
connection. It does not replay the request. A later request reconnects. Builds
that were already accepted remain owned by their lifecycle sockets and may
finish normally even if the control connection is subsequently lost.

The pool validates `maxParallelRequests` and never sends a request without an
available active-request token. This is capacity accounting, not a hidden
second execution scheduler: the existing Nix local-build job limit remains
authoritative, and the configured service capacity must be at least that job
limit for the benchmark. If the invariant is violated, the pool returns a
bounded error rather than blocking or silently falling back to another
transport.

## Ordinary pooled-output mode

An `external-build-v2` request for a derivation without `builder-rpc-v0` keeps
today's output behavior:

- `outputName` is empty;
- `scratchOutputs` contains the Nix-provided output paths;
- the resident executor captures into those paths;
- Nix executes ordinary `registerOutputs()`.

This mode isolates retained-connection savings from submitted-output behavior.

## Submitted-output mode

Eligible Shinobi edge derivations opt into `builder-rpc-v0` and continue to be
floating recursive SHA-256 CA derivations with exactly one output named `out`.
Nix already starts a per-goal restricted daemon and publishes its socket through
`NIX_REMOTE`. The external-builder request maps the sandbox-canonical socket
path to the physical `tmpDir` path using the existing prefix-only temporary-path
mapping.

For such a request:

- Nix sets `outputName` to `out`;
- no `$out` environment variable or ordinary scratch output is expected;
- the request must contain a `jitNativePath` specification;
- the service rejects generic command manifests in submitted mode.

The resident service owns one shared `BuilderRpcRuntime`, including its
connection pool. The executor creates a request-private staging path under that
goal's physical top temporary directory. It prepares and executes the existing
native JIT edge into that staging path. After command success and native
capture, it uses the existing `OutputSubmission` code through that shared
runtime to:

1. NAR-encode the staging output;
2. connect to the mapped `NIX_REMOTE` restricted-store socket;
3. call `AddToStoreScanning` with the derivation output store name and recursive
   SHA-256 content addressing;
4. call `SubmitOutput` for output `out`;
5. report successful `Completed` only after both operations succeed.

Nix then follows its existing `usingSubmitted` branch:

1. stop the per-goal restricted daemon;
2. query and validate the submitted path;
3. run `checkSubmittedOutputs()`;
4. register the derivation realisation;
5. unlock dependants immediately for this edge.

The local write-back store and registration broker remain active underneath the
restricted store. The experiment does not add another direct database path.

## Cancellation and failures

Every accepted request owns its PTY, lifecycle socket, process group, staging
tree, and submission operation.

- Cancellation is checked before command launch, during execution, before CA
  import, and after `SubmitOutput`.
- Cancellation or sibling-independent request failure kills and reaps only that
  request's process group.
- Command, capture, NAR encoding, restricted-store connection,
  `AddToStoreScanning`, or `SubmitOutput` failure produces a failed completion
  and no successful derivation realisation.
- If cancellation races after CA import, an unreferenced valid CA store path may
  remain. This is safe and garbage-collectable.
- If cancellation races after `SubmitOutput`, the submitted path may be visible
  to the dying goal, but a failed builder status prevents successful goal
  completion and realisation publication.
- A control connection failure does not implicitly cancel requests whose
  lifecycle sockets remain live.
- A lifecycle EOF is cancellation/failure for that request and must kill and
  reap its process group.
- Requests are never replayed automatically.

## Executor concurrency

`exec-serve` changes its version-2 connection handler from one synchronous
request to a receive loop. It parses and validates each request before sending
`Accepted`, then transfers the PTY and lifecycle FDs to a request thread and
immediately returns to the control receive loop.

Only the connection handler writes control replies, so `Accepted` and `Error`
messages cannot interleave. Request threads communicate terminal state only on
their lifecycle socket. The existing process-group cancellation and native
execution machinery is reused.

Control EOF stops admission on that connection. Accepted request threads retain
their own descriptors and finish independently. The listener remains available
for a replacement pooled connection.

## Configuration

The current baseline remains:

```json
{
  "systems": ["x86_64-linux"],
  "requiredSystemFeatures": ["shinobi-edge"],
  "socket": "/path/to/exec-submit.sock",
  "protocol": "external-build-v1"
}
```

Pooled ordinary outputs use:

```json
{
  "systems": ["x86_64-linux"],
  "requiredSystemFeatures": ["shinobi-edge"],
  "socket": "/path/to/exec-submit.sock",
  "protocol": "external-build-v2"
}
```

Submitted outputs use the same version-2 entry, with edge derivations also
requiring `builder-rpc-v0`. Add the experimental Shinobi gate
`NN_EXTB_SUBMIT=1` to make the real-edge constructors emit that requirement and
the corresponding native submitted-output request. The default remains ordinary
version-1 output handling.

The benchmark harness exposes independent cells rather than silently enabling
both changes:

```text
EXTB_PROTOCOL=external-build-v1 NN_EXTB_SUBMIT=0  # current baseline
EXTB_PROTOCOL=external-build-v2 NN_EXTB_SUBMIT=0  # retained connection only
EXTB_PROTOCOL=external-build-v2 NN_EXTB_SUBMIT=1  # retained + submitted output
```

`external-build-v1` with `NN_EXTB_SUBMIT=1` is rejected before scheduling.

## Instrumentation

Extend aggregate statistics without adding per-edge log spam.

Nix records:

- control connections, successful handshakes, requests, reconnects, and
  protocol failures;
- connect plus `Hello` time;
- `Build` send plus `Accepted` time;
- restricted-daemon setup time;
- submitted-output checking time;
- realisation-registration time.

The resident executor records:

- the existing prepare, command, and capture times;
- NAR encoding time and encoded bytes;
- `AddToStoreScanning` time;
- `SubmitOutput` time;
- submitted-output successes and failures;
- ordinary versus submitted requests on the pooled connection.

Statistics are available through the existing executor statistics socket and a
single Nix-side summary at worker teardown when the prototype stats gate is
enabled.

## Verification

### Focused Nix tests

- Parse and round-trip both socket protocol names.
- A fake version-2 service receives multiple requests after one `Hello`.
- Concurrent requests receive independent PTY and lifecycle descriptors.
- Losing the control connection does not replay a request.
- A subsequent request reconnects after invalidation.
- Version 1 still rejects `builder-rpc-v0`.
- Version 2 completes a real single-output floating CA derivation through
  `AddToStoreScanning` and `SubmitOutput`.
- Submission failure and cancellation do not publish a derivation realisation.

### Focused Shinobi tests

- One version-2 control connection accepts multiple builds.
- Two accepted builds can execute concurrently and complete out of order.
- Cancellation of one request does not affect another request on the same
  control connection.
- Submitted native execution stages, imports, and submits exactly output `out`.
- Cancellation before import performs neither builder-RPC operation.
- Failure after import but before successful completion is reported without a
  false success.
- Existing version-1 ordinary-output tests remain green.

## Cold-build benchmark gate

All performance cells use EXT4 for the run store and build scratch space. They
use the same source tree, toolchain seed, overlay, farms, cache levers, job count,
and daemon options. Set:

```text
JIT_CHUNK=0
NN_CHAIN_COALESCE=0
NN_READY_BATCH=0
JIT_JOBS=24
```

Run these cells from equivalent fresh stores:

1. version 1, ordinary outputs;
2. version 2, ordinary outputs;
3. version 2, submitted outputs;
4. repeat cell 1 and the fastest correct candidate.

Run the 1,280-edge Chromium `libbase` cone first, followed by the preserved
Mojo-scale cone. For every cell require:

- the expected built-edge count;
- no missing or invalid paths;
- identical final CA output identities to the ordinary-output baseline;
- two clean no-op passes;
- no executor or registration-broker failure;
- complete aggregate timing snapshots.

The combined mode must improve cold wall time by at least 15% on both
representative cones before a full Chromium run. Connection reuse may be kept
independently if its repeatable improvement is smaller, because it has no output
semantic cost. If submitted outputs regress, use the phase statistics to decide
whether NAR encoding, restricted-daemon setup, CA import, or submitted-output
checking dominates; do not proceed to full Chromium with it.

## Expected interpretation

Connection reuse is expected to be a small improvement: it removes `connect`,
`Hello`, service connection-thread setup, and teardown, but not per-edge goals or
commands.

Submitted outputs are deliberately uncertain. They skip ordinary scratch-output
finalisation but add NAR encoding and a per-goal restricted-store round trip. A
negative result is useful: it would show that restoring `submit-v1` semantics is
not the missing LLVM advantage and would justify testing a more radical
coordinator-owned build session next.

## Follow-up boundary

If the combined mode misses the gate, the next architectural experiment is one
coordinator-owned build session with shared execution workspace and streamed
per-edge CA registrations. That design is intentionally excluded here because it
removes per-edge `DerivationGoal` execution rather than optimizing the existing
external-builder path.
