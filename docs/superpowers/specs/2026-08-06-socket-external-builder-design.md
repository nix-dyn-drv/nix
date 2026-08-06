# Socket-native external builders

**Date:** 2026-08-06
**Status:** Approved prototype design
**Target branch:** `slim-on-master`

## Summary

Add an opt-in Unix-socket transport to Nix's experimental `external-builders` interface. A socket external builder is an already-running, explicitly configured service. For each derivation, Nix connects to that service and submits the normal external-build manifest without spawning a helper process.

The first implementation preserves the ordinary external-builder output model:

```text
Nix build goal
    -> socket Build request
    -> persistent service executes the builder
    -> builder writes Nix-provided scratch output paths
    -> socket Completed response
    -> Nix validates, hashes, scans, moves, and registers outputs normally
```

Content-addressed output handling remains entirely in Nix. In particular, the socket service does not choose or submit final CA store paths. The existing write-back registration broker remains responsible for accelerating the final metadata registration step.

This removes the current per-derivation `nn-forward` process and PTY handshake adapter. It does not remove per-edge filesystem view preparation, command execution, output capture, or Nix output finalization.

## Goals

1. Execute ordinary external-builder derivations through one pre-existing persistent service with no per-build helper process.
2. Preserve existing build logs, readiness handling, cancellation, exit status, output checking, CA hashing, reference scanning, and registration semantics.
3. Support many concurrent builds safely.
4. Fail clearly and deterministically when the service is unavailable or violates the protocol.
5. Keep existing `program`/`args` external-builder entries behaviorally unchanged.
6. Make a later multiplexed persistent control connection an implementation upgrade rather than a protocol redesign.
7. Provide a controlled A/B harness switch between the existing relay path and the socket-native path.

## Non-goals

The first implementation does not:

- launch, supervise, restart, or shut down the persistent service;
- multiplex multiple builds over one retained control connection;
- implement `builder-rpc-v0` output submission for socket builders;
- change Nix's output registration or content-addressing algorithms;
- eliminate the service's per-build command child process;
- sandbox the persistent service or change its credentials per request;
- fall back to a process external builder after a socket failure;
- support non-Linux hosts or non-Unix transports.

The service lifecycle belongs to the harness or service manager. A later design may add Nix-managed lifecycle without changing the request protocol.

## Configuration

Existing entries remain valid:

```json
{
  "systems": ["x86_64-linux"],
  "program": "/path/to/helper",
  "args": ["arg"]
}
```

A socket entry is written as:

```json
{
  "systems": ["x86_64-linux"],
  "socket": "/path/to/exec.sock",
  "protocol": "external-build-v1"
}
```

`systems` and `requiredSystemFeatures` retain their current matching semantics. Exactly one transport is selected:

- process transport requires `program` and permits `args`;
- socket transport requires an absolute `socket` bound as `SOCK_SEQPACKET`, requires `protocol = "external-build-v1"`, and rejects `program` or non-empty `args`.

Unknown protocols, relative socket paths, contradictory fields, and missing transport fields fail while parsing the setting. A configured socket endpoint is trusted to the same degree as a configured executable. Configuration access and Unix socket permissions are the trust boundary.

Socket v1 rejects derivations requiring `builder-rpc-v0` with a direct diagnostic. Recursive output submission may be added separately after the ordinary output path is validated.

## Architecture

```text
client
  | worker protocol
  v
Nix daemon worker / build goal
  | one external-build-v1 control connection per active build
  | + PTY slave FD
  | + lifecycle socket FD
  v
pre-existing persistent external-builder service
  | child command
  v
compiler / linker / action
```

The socket service may handle many accepted connections concurrently. Nix's normal build scheduling remains the concurrency authority.

The first implementation opens one control connection per build. This is a socket creation, not a process creation. Per-build logs and lifecycle use dedicated descriptors, so the control connection is not required after acceptance.

### Future multiplexing

Every request carries a unique request ID. Logs use a per-build PTY and completion/cancellation use a per-build lifecycle socket. Consequently, a later multiplexed implementation can retain a negotiated control connection and send several request-ID-tagged `Build` messages over it. The build request, executor, output model, and lifecycle protocol do not change; only control-connection pooling and concurrent submission are added.

## Protocol

The transport uses a framed Unix-domain `SOCK_SEQPACKET` protocol named `external-build-v1`. Packets contain a fixed magic, wire version, message tag, bounded payload length, and message-specific payload. The implementation rejects unknown tags, unsupported versions, oversized payloads, trailing bytes, missing descriptors, and extra descriptors.

The message state machine is:

```text
connect
  <- Hello(protocol, capabilities, maxParallelRequests)
  -> Build(requestId, manifestSize, manifest FD, PTY FD, lifecycle FD)
  <- Accepted(requestId)
  [control connection may close]

lifecycle FD:
  -> Cancel(requestId)              optional
  <- Completed(requestId, waitStatus, diagnostic)
```

The manifest carries the same logical fields as today's `build.json`: builder, arguments, environment, system, temporary directories, logical and physical store directories, input paths when enabled, and scratch output paths. Nix serializes it into a sealed `memfd` rather than writing and rereading `build.json`. Before submission Nix applies `F_SEAL_WRITE`, `F_SEAL_GROW`, `F_SEAL_SHRINK`, and `F_SEAL_SEAL`. The service verifies the advertised size, file size, and seals before parsing. This prevents mutation after acceptance and avoids Unix packet-size limits. The service then applies the same logical-store and sandbox-temporary-path mappings as the current `exec-serve` manifest parser.

The build packet transfers exactly three descriptors with `SCM_RIGHTS`, in a fixed order:

1. the sealed manifest `memfd`;
2. the PTY slave used for readiness, structured logs, stdout, and stderr;
3. one end of a per-build lifecycle socket pair.

The control packet remains small regardless of manifest size. The manifest has an explicit maximum size, and its JSON strings and collections retain the existing external-builder semantic checks. Control-packet collection and string limits match or tighten the previous persistent-builder protocol limits.

## Build lifecycle

### Submission and readiness

Nix prepares the derivation exactly as for an ordinary external builder: output locks, scratch output paths, rewritten environment, temporary directories, log PTY, and output bookkeeping are established before submission.

Nix connects to the configured socket and waits up to two seconds for a valid `Hello`. It sends `Build` plus the three descriptors and waits up to two seconds for the matching `Accepted`. Acceptance means that the service owns the request and lifecycle descriptor; it does not mean that the command has started. Build execution itself has no transport-specific timeout; the derivation's existing timeout remains authoritative.

The service prepares the build view and writes the existing `\x02\n` readiness record to the PTY immediately before command execution can produce log output. Nix continues to consume readiness and logs using its existing builder-output path.

### Execution and output capture

The service executes the manifest command with the supplied environment and working directory. Shinobi's service may choose its direct Rust argv path or Bash fallback exactly as it does today.

For every declared output, the command or service-side capture logic writes the Nix-provided scratch output path. On successful command exit, service-side capture must also succeed before the service reports success. Capture failures are reported as failed completions.

The service never reports a final store path. After a successful `Completed`, Nix runs the ordinary `registerOutputs()` flow. That flow checks declared outputs, canonicalizes metadata, scans references, hashes contents, computes CA paths, moves outputs into place, and registers paths and realisations. With `local-writeback`, the final registration uses the daemon-wide broker exactly as it does for process external builders.

### Completion

`Completed.waitStatus` uses the POSIX wait-status representation expected by Nix rather than an ambiguous shell exit code. `diagnostic` is bounded and supplements, rather than replaces, the PTY log.

Nix accepts one terminal completion per request. A mismatched request ID, duplicate completion, invalid status, malformed message, or lifecycle EOF before completion fails the build. Output registration never begins after an invalid or failed completion.

### Cancellation

When Nix cancels a build, it sends `Cancel` over the lifecycle socket. The service terminates the complete command process group, reaps it, skips successful output capture, and returns one terminal `Completed`. Nix waits up to two seconds for this acknowledgement, then closes the lifecycle socket and fails the build if the service does not respond.

Closing the control connection after `Accepted` does not cancel a build. Closing the lifecycle connection or losing its peer does cancel it. This separation permits future control-connection multiplexing.

## Failure behavior

- Connect failure, `Hello` timeout, protocol mismatch, or rejection before `Accepted` fails the build as an external-builder setup failure.
- There is no implicit process fallback. Silent fallback would change the execution environment and invalidate performance measurements.
- A service disconnect after `Accepted` fails only the affected request. Scratch outputs are not registered.
- The next build opens a fresh connection, allowing an externally restarted service to recover without restarting Nix.
- A command failure is reported with its real wait status and accumulated build log.
- A capture failure is a build failure even when the command itself exited successfully.
- Nix closes all received/sent descriptors on every error path.
- The service must reject requests above its advertised concurrency rather than accepting work it cannot track.

The socket service is explicitly trusted and normally runs outside Nix's per-build sandbox. This matches the current Shinobi `exec-serve` deployment. General credential-changing or sandbox-provider semantics require a separate design.

## Implementation boundaries

### Nix

- Extend `ExternalBuilder` with a validated process-or-socket transport variant.
- Add bounded `external-build-v1` framing and message types.
- Serialize each manifest into a sealed `memfd` and transfer it with the build descriptors.
- Add a socket-backed `ExternalDerivationBuilder` execution path that owns no child PID.
- Reuse the existing PTY reader and output-finalization path.
- Track a lifecycle descriptor in place of `pid` for socket builds.
- Integrate cancellation and terminal completion into `killChild()` and `unprepareBuild()` without affecting process builders.
- Retain the current process builder implementation as the default and compatibility reference.

The previous internal persistent-builder prototype is a reference for descriptor passing, wait-status handling, cancellation, and no-PID builder state. Its executable pooling and daemon-owned service lifecycle are not restored for this prototype.

### Shinobi

- Add `external-build-v1` listener support to `nix-ninja exec-serve`.
- Refactor manifest parsing so the same execution preparation consumes an in-memory manifest rather than a `build.json` path.
- Write readiness and logs to the passed PTY.
- Send completion and handle cancellation on the lifecycle socket.
- Preserve direct-command versus Bash classification and existing capture behavior.
- Keep `nn-forward` and the legacy stream protocol available for controlled A/B comparison during validation.

### Harness

Add an environment switch selecting one of:

```text
relay   = process external builder -> nn-forward -> exec.sock
socket  = Nix socket external builder -> exec-serve
```

Both modes use the same persistent executor binary, build plan, store, job count, environment, and overlay. The harness starts `exec-serve` before the Nix daemon and stops it afterward. A missing socket is a startup error in socket mode.

## Verification

### Unit tests

- Parse and serialize legacy process entries without behavior changes.
- Parse a valid socket entry.
- Reject mixed, missing, relative-path, and unsupported-protocol configurations.
- Round-trip every protocol frame.
- Reject malformed headers, unknown tags, oversized strings/collections, truncated packets, trailing bytes, invalid statuses, mismatched request IDs, and incorrect FD counts.
- Reject an unsealed, writable, resized, or size-mismatched manifest descriptor.
- Verify the state machine accepts exactly one terminal completion.

### Functional tests

- A fake persistent service builds an ordinary derivation, streams logs, writes `$out`, and produces the expected result.
- A floating recursive CA derivation is written to its scratch output by the service; Nix computes the expected final CA path, registers its path info and realisation, and treats a second build as already valid.
- Existing process external-builder tests pass unchanged.
- Socket mode rejects `builder-rpc-v0` with the documented diagnostic.
- Command failure, capture failure, disconnect before acceptance, disconnect after acceptance, malformed response, readiness timeout, completion timeout, and service rejection all fail without registering an output.
- Cancellation kills and reaps the complete command process group and leaves no accepted output.
- Thirty-two independent builds execute concurrently through one service PID. The test records concurrent service requests and proves no configured helper executable ran.
- Service restart between two builds succeeds through fresh connections without restarting the Nix process.

### Integration and performance validation

Run the Chromium harness first in legacy relay mode and then in socket mode against equivalent fresh store snapshots. Record:

- cold wall time;
- executor completions and direct/Bash split;
- process counts, proving `nn-forward` is absent in socket mode;
- CPU utilization and compiler-count sawtooth;
- no-op wall time;
- one leaf edit and repeat;
- one medium edit and repeat;
- CA path validity and final build success.

The socket transport is validated when it completes a full Chromium build correctly, retains incremental behavior, spawns no per-edge relay process, and shows no regression in output identities or existing external-builder behavior. Performance improvement is measured but is not a correctness gate.

## Rollout

The feature remains behind the existing experimental `external-builders` gate and requires an explicit socket entry. Legacy process entries are unaffected. The Chromium harness exposes socket mode as opt-in until correctness and incremental measurements are complete.

After validation, multiplexing may replace per-build control connections. Nix-managed service lifecycle, `builder-rpc-v0`, and general sandbox-provider semantics each require separate follow-up designs.
