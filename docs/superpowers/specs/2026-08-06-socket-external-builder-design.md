# Socket-native external-builder MVP

**Date:** 2026-08-06
**Status:** Approved design, revised for performance-reconnaissance MVP
**Target branch:** `slim-on-master`

## Summary

Add a Unix-socket transport to Nix's experimental `external-builders` interface so Nix can submit builds directly to an already-running persistent service without spawning one helper process per derivation.

This is a working reconnaissance prototype, not an upstream-ready implementation. It should reuse the protocol and no-child-PID machinery from the earlier internal persistent-builder experiment rather than inventing an ad-hoc transport:

- `src/libstore/include/nix/store/build/persistent-builder-protocol.hh` at `a2158179a`;
- `src/libstore/unix/build/persistent-builder-protocol.cc` at `a2158179a`;
- the submitted-worker lifecycle in `src/libstore/unix/build/derivation-builder.cc` at `a2158179a`;
- the request/FD handling in `src/libstore/unix/build/persistent-builder-pool.cc` at `a2158179a`.

The old pool launched and supervised a persistent builder inside Nix. This MVP keeps the protocol, descriptor passing, completion, and cancellation concepts but replaces the pool and launcher with a connection to a configured pre-existing socket.

The build lifecycle is:

```text
Nix build goal
    -> connect to configured SOCK_SEQPACKET service
    -> send Build request + PTY FD + lifecycle FD
    -> persistent service executes the builder
    -> builder writes Nix-provided scratch outputs
    -> service sends Completed
    -> Nix performs ordinary output validation and CA finalization
```

The purpose is to measure whether removing `nn-forward`, per-build `execve()`, and the process/PTY adapter materially improves Chromium build time. Correct output behavior is required; exhaustive hardening, portability, and upstream API quality are not.

## Scope

### Included

- A socket transport selected explicitly in an `external-builders` entry.
- A pre-existing, harness-managed Unix `SOCK_SEQPACKET` service.
- Reuse of the previous persistent-builder packet encoding and request state machine.
- One socket connection per build for the first implementation.
- PTY FD passing for readiness and logs.
- A per-build lifecycle FD for completion and cancellation.
- No child PID in Nix for socket-backed builds.
- Normal external-builder scratch output behavior.
- Nix-side CA hashing, reference scanning, final path computation, and registration.
- Concurrent requests to one persistent `nix-ninja exec-serve` process.
- A harness switch between the existing `nn-forward` relay and direct socket submission.
- Focused unit/functional tests needed to trust correctness and timing results.

### Deferred

- Nix launching, supervising, restarting, or shutting down the service.
- Multiplexing many builds over one retained control connection.
- `builder-rpc-v0` output submission.
- A public/general protocol commitment or stable compatibility guarantees.
- Cross-platform support.
- Authentication beyond the explicitly configured socket and its filesystem permissions.
- Exhaustive hostile-input testing, fuzzing, and every failure-injection permutation.
- Refactoring the prototype into ideal upstream abstractions.
- Automatic fallback from socket mode to the process transport.

The implementation may carry prototype naming and narrowly-scoped branches where that substantially reduces time to a Chromium measurement. It must not silently weaken output correctness.

## Configuration

Existing process entries remain unchanged:

```json
{
  "systems": ["x86_64-linux"],
  "program": "/path/to/helper",
  "args": ["arg"]
}
```

The MVP adds:

```json
{
  "systems": ["x86_64-linux"],
  "socket": "/path/to/exec.sock",
  "protocol": "external-build-v1"
}
```

`systems` and `requiredSystemFeatures` retain their current matching behavior. A socket entry requires an absolute socket path and rejects simultaneous `program`/`args`. The configured endpoint is trusted equivalently to the existing configured executable.

Socket v1 supports ordinary external-builder outputs only. A derivation requiring `builder-rpc-v0` is rejected clearly instead of entering an untested partial mode.

## Reused protocol

Restore/adapt the old `PersistentBuilderMessage` wire implementation rather than redesigning it. The relevant messages are:

```text
Hello
Build
Accepted
Error
Completed
Cancel
```

The server sends `Hello` after accepting a connection. Nix sends one `Build` packet with two `SCM_RIGHTS` descriptors:

1. the PTY slave used for the existing readiness byte, stdout/stderr, and structured logs;
2. one end of a per-build lifecycle socket pair.

The service replies with `Accepted` on the control connection. It writes the existing `\x02\n` readiness record and build logs through the PTY. It sends `Completed(requestId, waitStatus, diagnostic)` through the lifecycle socket after command execution and service-side output capture finish.

The old bounded packet codec, request-ID checks, FD-count checks, and POSIX wait-status representation are retained. The MVP may use the existing 8 MiB packet bound. Chromium runs already use the lean-manifest setting, so proving a general large-manifest transport is deferred.

### Build request

Reuse `PersistentBuildRequest` and extend it only with fields needed to represent today's external-builder manifest without writing `build.json`:

- request ID and derivation name;
- builder argv;
- rewritten environment;
- physical working directory;
- input paths when the lean-manifest lever is off;
- scratch output name/path pairs;
- logical and physical store directories;
- sandbox and physical temporary directory prefixes.

The service uses the same logical-store and sandbox-temporary-path mapping rules as the current `manifest_command()`. Shinobi's `jitNativePath` spec remains a pass-as-file input; this protocol removes only `build.json`, not the existing native edge specification.

## Nix lifecycle

The existing `ExternalDerivationBuilder` continues to prepare locks, scratch outputs, environment, temporary directories, and the log PTY. For a socket entry it then:

1. connects to the configured endpoint;
2. validates the server's `Hello`;
3. creates a lifecycle socket pair;
4. constructs and sends `PersistentBuildRequest` with the PTY and service lifecycle FDs;
5. waits for matching `Accepted`;
6. records a socket-backed build state instead of a `Pid`;
7. returns the normal PTY master to the build goal.

The previous submitted-worker changes to `DerivationBuilderImpl` are the implementation reference for a build with no child PID. On PTY EOF, `unprepareBuild()` reads the matching terminal completion from the lifecycle FD and uses its wait status in the existing success/failure path.

On cancellation, Nix sends `Cancel`. The service kills and reaps the command process group and reports terminal completion. For the MVP, the old bounded cancellation behavior is sufficient.

Connection, handshake, or protocol failure fails the affected build. There is no process fallback. A subsequent build opens a fresh connection, so an externally restarted service can recover without a Nix restart.

## Outputs and CA behavior

This MVP follows the normal external-builder path.

The request contains the same environment and `scratchOutputs` mapping that Nix currently writes into `build.json`. The command or `exec-serve` capture logic writes those scratch paths. A successful `Completed` reports only build status; it does not submit a final store path.

Nix then runs its existing `registerOutputs()` path:

1. verify every declared scratch output;
2. canonicalize metadata;
3. scan references;
4. hash content;
5. compute the final CA store path;
6. move the output into place;
7. register path metadata and the derivation realisation.

When the daemon uses `local-writeback`, the final registration continues through the daemon-wide broker. Socket execution must therefore produce the same output identities and store metadata as the relay transport.

## Shinobi service

`nix-ninja exec-serve` gains an `external-build-v1` listener mode using the restored packet codec. It:

- accepts concurrent connections;
- sends `Hello`;
- receives one request and its two descriptors;
- acknowledges ownership with `Accepted`;
- converts the request into the existing native or shell execution representation;
- writes readiness and logs through the passed PTY;
- preserves direct-command versus Bash classification;
- performs existing output capture;
- sends the real wait status or a capture failure through the lifecycle FD;
- handles `Cancel` by terminating the command process group.

The existing legacy stream listener and `nn-forward` remain available for the A/B baseline.

## Harness

Add a simple mode switch:

```text
EXTB_TRANSPORT=relay   # existing nn-forward path
EXTB_TRANSPORT=socket  # new direct Nix -> exec-serve path
```

Both modes use the same executor binary, build plan, environment, overlay, store variant, and job counts. The harness starts `exec-serve` before the Nix daemon and treats a missing socket as a startup error.

Do not change ZFS settings, concurrency, chunking, farm behavior, or cache levers in the transport A/B. Those are separate experiments.

## Focused verification

The MVP needs enough evidence to make its performance result meaningful:

1. Restore/adapt the previous protocol round-trip and FD-count unit tests.
2. Add configuration tests for a valid socket entry and conflicting process/socket fields.
3. Add one functional ordinary-output build through a fake persistent service.
4. Add one floating recursive CA output test proving Nix computes and registers the final path.
5. Add one command-failure test proving failed scratch output is not registered.
6. Add one cancellation test proving the service reaps the command.
7. Run several independent builds concurrently through one service PID and verify no `nn-forward` process is involved.
8. Keep the existing process external-builder functional test passing.
9. Run the relevant libstore tests and Shinobi tests.

After those pass, validate on the preserved Chromium store:

1. capture the current relay run's completion, no-op, and small incremental timings;
2. rebuild Nix and Shinobi with socket support;
3. restart against the same completed store state;
4. capture socket-mode no-op and the same incremental edits;
5. use equivalent fresh ZFS snapshots for any cold relay/socket comparison;
6. record executor counts, process counts, CPU utilization, wall time, and final store validity.

The prototype succeeds if socket mode completes correct CA builds, preserves Chromium incremental behavior, spawns no per-edge relay, and yields trustworthy comparative timing. It does not need an upstream-quality public interface or exhaustive production hardening.

## Follow-up boundary

If the timing result justifies further work, the next iteration can retain control connections and multiplex request-ID-tagged builds. Because logs and lifecycle are already per-build descriptors, that change can reuse the same request and completion protocol.

Nix-managed service lifecycle, general sandbox-provider semantics, `builder-rpc-v0`, large-manifest transport, and upstream cleanup remain independent follow-up work.
