# Socket External Builder MVP Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Let Nix submit ordinary external-builder jobs directly to a harness-managed Shinobi Unix socket, without spawning `nn-forward`, while preserving Nix-side CA output finalization and supporting a Chromium retry.

**Architecture:** Restore the bounded `PersistentBuilderMessage` codec from the earlier in-daemon worker experiment and adapt its submitted-worker/no-child lifecycle to an explicitly configured external-builder socket. Shinobi accepts one `SOCK_SEQPACKET` connection per request, receives the build request plus PTY/lifecycle descriptors, reuses its current manifest execution and output-capture logic, and reports a POSIX wait status on the lifecycle socket. The relay transport remains available for A/B comparison.

**Tech Stack:** C++23, Nix libstore/Unix builder lifecycle, Unix `SOCK_SEQPACKET` + `SCM_RIGHTS`, Rust 2024/std/libc, Bash benchmark harness, Meson/GoogleTest, Cargo tests.

## Global Constraints

- This is a performance-reconnaissance MVP, not an upstream-ready public protocol.
- Reuse the prior persistent-builder packet encoding and no-child lifecycle; do not introduce a second ad-hoc wire format.
- Socket v1 supports ordinary scratch outputs only; Nix remains responsible for CA hashing, moving, and registration.
- Keep the existing process external-builder path and `nn-forward` relay available.
- Use one socket connection per build; retained multiplexed control connections are deferred.
- Do not silently fall back from socket to process mode.
- Keep the Chromium transport comparison per-edge/non-chunked and do not change ZFS, concurrency, farm, or cache settings in the A/B.
- Preserve all unrelated registration-broker work already present in the Nix worktree.

---

## File map

- `src/libstore/include/nix/store/build/persistent-builder-protocol.hh`: shared Nix-side message types, packet bounds, and send/receive API restored from `207b1236e`/`aae2f4280`.
- `src/libstore/unix/build/persistent-builder-protocol.cc`: bounded packet codec and descriptor transfer implementation.
- `src/libstore-tests/persistent-builder-protocol.cc`: wire round-trip, validation, and FD-transfer regression tests.
- `src/libstore/include/nix/store/build/derivation-builder.hh`: external-builder process-or-socket configuration model.
- `src/libstore/build/derivation-builder.cc`: JSON parsing/serialization and configuration validation.
- `src/libstore/unix/build/derivation-builder-impl.hh`: socket-backed request state stored in place of a child PID.
- `src/libstore/unix/build/derivation-builder.cc`: completion, cancellation, and common no-child status handling.
- `src/libstore/unix/build/external-derivation-builder.cc`: request construction, socket handshake, and descriptor submission.
- `src/libstore/{include/nix/store,unix}/meson.build`, `src/libstore-tests/meson.build`: compile the restored protocol and tests.
- `crates/nix-ninja/src/persistent_builder/protocol.rs`: already-compatible Rust codec; only protocol assertions needed.
- `crates/nix-ninja/src/persistent_builder/external_server.rs`: listener/connection lifecycle and ordinary external-build execution.
- `crates/nix-ninja/src/persistent_builder/{mod.rs,server.rs}`: expose `external-build-v1` serving without disturbing old `fork-v1`/`submit-v1` modes.
- `crates/nix-ninja/src/jit.rs`: factor manifest-field execution into a request-backed representation shared by relay and socket paths.
- `crates/nix-ninja/src/main.rs`: expose the socket-server mode through `exec-serve` configuration.
- `bench/tramp-vs-coord/harness/chromium-realw.sh`: `EXTB_TRANSPORT=relay|socket`, socket startup gate, and external-builder JSON.
- `bench/tramp-vs-coord/harness/chromium-grid-{base,chrome}.sh`: transport/non-chunk banner and experiment defaults.
- `bench/tramp-vs-coord/harness/chromium-tools.sh`: stage and overlay the V8 startup blob required by code-cache edges.
- `bench/tramp-vs-coord/harness/test-socket-external-builder.sh`: focused harness configuration and process-count smoke test.

---

### Task 1: Restore and prove the shared persistent-builder wire protocol

**Files:**
- Create: `src/libstore/include/nix/store/build/persistent-builder-protocol.hh`
- Create: `src/libstore/unix/build/persistent-builder-protocol.cc`
- Create: `src/libstore-tests/persistent-builder-protocol.cc`
- Modify: `src/libstore/include/nix/store/meson.build`
- Modify: `src/libstore/unix/meson.build`
- Modify: `src/libstore-tests/meson.build`

**Interfaces:**
- Produces: `PersistentBuilderMessage`, `PersistentBuildRequest`, `PersistentBuildCompleted`, `sendPersistentBuilderMessage(int, const PersistentBuilderMessage &, std::span<const int>)`, and `receivePersistentBuilderMessage(int)`.
- Consumes: `AutoCloseFD`, `SysError`, and Unix `sendmsg`/`recvmsg` conventions already used by libstore.

- [ ] **Step 1: Restore the old protocol tests as failing tests**

  Copy the protocol tests from `a2158179a:src/libstore-tests/persistent-builder-protocol.cc`, retaining golden-frame, duplicate-key, bounds, truncation, and one/two-FD transfer cases. Add a case that sends a `Build` with two descriptors and a `Completed` with `exitStatus = 1 << 8`.

- [ ] **Step 2: Run the focused test and confirm the missing source/API failure**

  Run: `nix develop -c meson test -C build nix-store-tests --test-args='--gtest_filter=PersistentBuilderProtocol*' --print-errorlogs`

  Expected: compilation fails because the protocol header/source are not present in this branch.

- [ ] **Step 3: Restore the bounded codec and Meson entries**

  Restore the final protocol files from `a2158179a`, including `Hello`, `Build`, `Accepted`, `Completed`, and `Cancel`; keep the 8 MiB packet, 1 MiB string, and 64K collection limits. Add only the Meson source/header/test entries, not the old Nix-managed worker pool.

- [ ] **Step 4: Run the focused protocol test**

  Run: `nix develop -c meson test -C build nix-store-tests --test-args='--gtest_filter=PersistentBuilderProtocol*' --print-errorlogs`

  Expected: all persistent-builder protocol cases pass, including two-FD transfer.

- [ ] **Step 5: Commit only Task 1 files**

  ```bash
  git add src/libstore/include/nix/store/build/persistent-builder-protocol.hh \
    src/libstore/unix/build/persistent-builder-protocol.cc \
    src/libstore-tests/persistent-builder-protocol.cc \
    src/libstore/include/nix/store/meson.build src/libstore/unix/meson.build \
    src/libstore-tests/meson.build
  PRE_COMMIT_ALLOW_NO_CONFIG=1 git commit -m 'prototype: restore persistent builder wire protocol'
  ```

### Task 2: Add a socket-backed external-builder configuration and no-PID lifecycle

**Files:**
- Modify: `src/libstore/include/nix/store/build/derivation-builder.hh`
- Modify: `src/libstore/build/derivation-builder.cc`
- Modify: `src/libstore/unix/build/derivation-builder-impl.hh`
- Modify: `src/libstore/unix/build/derivation-builder.cc`
- Modify: `src/libstore/unix/build/external-derivation-builder.cc`
- Test: `src/libstore-tests/derivation-advanced-attrs.cc` or a new narrowly named `src/libstore-tests/external-builder.cc`

**Interfaces:**
- Consumes: Task 1 protocol API.
- Produces: `ExternalBuilder::socket`, `ExternalBuilder::protocol`, and `SocketExternalBuild { uint64_t requestId; AutoCloseFD lifecycle; }`; `ExternalDerivationBuilder::startChild()` selects process or socket transport.

- [ ] **Step 1: Add failing configuration tests**

  Test that this parses:

  ```json
  {"systems":["x86_64-linux"],"socket":"/tmp/exec.sock","protocol":"external-build-v1"}
  ```

  Test rejection of a relative socket, missing/unknown protocol, simultaneous `program` and `socket`, and `args` without `program`. Retain round-trip coverage for the existing process entry.

- [ ] **Step 2: Run the focused configuration tests**

  Run: `nix develop -c meson test -C build nix-store-tests --test-args='--gtest_filter=ExternalBuilder*' --print-errorlogs`

  Expected: socket-entry tests fail before fields and validation exist.

- [ ] **Step 3: Implement the tagged process-or-socket configuration**

  Extend `ExternalBuilder` with optional `program`/`socket` transport fields (or an equivalent small variant), validate exactly one transport, require absolute socket paths and literal protocol `external-build-v1`, and keep existing system/feature matching unchanged.

- [ ] **Step 4: Add failing lifecycle tests around a fake seqpacket server**

  The fake service must send `Hello(external-build-v1)`, receive `Build` with exactly two descriptors, write `\x02\n` to the PTY, write a selected `Completed` to the lifecycle descriptor, and observe `Cancel` when the build is killed. Assert that success reaches normal `registerOutputs()`, a nonzero wait status fails without registering output, and cancellation closes/reaps the request.

- [ ] **Step 5: Run the lifecycle tests and confirm process-only assumptions fail**

  Run: `nix develop -c meson test -C build nix-store-tests --test-args='--gtest_filter=SocketExternalBuilder*' --print-errorlogs`

  Expected: failure where the builder requires `pid != -1` or cannot submit a socket request.

- [ ] **Step 6: Implement request submission and no-child completion**

  In socket mode, connect `AF_UNIX/SOCK_SEQPACKET`, receive and validate `Hello`, create a seqpacket lifecycle pair, send the existing external-builder environment/argv/cwd/input/scratch-output data plus PTY slave and service lifecycle FD, and retain the client lifecycle FD in `SocketExternalBuild`. Branch `unprepareBuild()` to read matching `Completed` instead of waiting on `Pid`, then feed its POSIX status through the same success/failure and ordinary `registerOutputs()` path. Branch `killChild()` to send `Cancel(requestId)` and consume terminal completion. Reject `usingSubmitted`/`builder-rpc-v0` in socket mode.

- [ ] **Step 7: Run focused and existing external-builder tests**

  Run: `nix develop -c meson test -C build nix-store-tests --test-args='--gtest_filter=ExternalBuilder*:SocketExternalBuilder*' --print-errorlogs`

  Run: `nix develop -c meson test -C build functional-external-builders --print-errorlogs`

  Expected: socket success/failure/cancellation pass and the process transport remains green.

- [ ] **Step 8: Commit only Task 2 files**

  ```bash
  git add src/libstore/include/nix/store/build/derivation-builder.hh \
    src/libstore/build/derivation-builder.cc \
    src/libstore/unix/build/derivation-builder-impl.hh \
    src/libstore/unix/build/derivation-builder.cc \
    src/libstore/unix/build/external-derivation-builder.cc \
    src/libstore-tests/external-builder.cc src/libstore-tests/meson.build
  PRE_COMMIT_ALLOW_NO_CONFIG=1 git commit -m 'prototype: submit external builds over unix socket'
  ```

### Task 3: Serve ordinary external builds from the persistent Shinobi process

**Files:**
- Create: `crates/nix-ninja/src/persistent_builder/external_server.rs`
- Modify: `crates/nix-ninja/src/persistent_builder/mod.rs`
- Modify: `crates/nix-ninja/src/persistent_builder/server.rs`
- Modify: `crates/nix-ninja/src/jit.rs`
- Modify: `crates/nix-ninja/src/main.rs`

**Interfaces:**
- Consumes: the existing Rust `persistent_builder::protocol::{Message, BuildRequest, recv_message, send_message}` wire implementation and Task 2 request fields.
- Produces: `persistent_builder::serve_external(path: &Path) -> anyhow::Result<()>` and a request-backed execution constructor sharing `ManifestExecution` with `manifest_command()`.

- [ ] **Step 1: Add failing codec-compatibility and server tests**

  Extend the existing Rust protocol golden tests with the exact C++ `Build` and `Completed` frames from Task 1. Add a server test that connects to a filesystem seqpacket listener, validates `Hello.external-build-v1`, transfers PTY/lifecycle FDs, executes `/bin/sh -c 'printf socket-ok; mkdir -p "$out"'` in a temporary directory, receives readiness/log data, and receives status zero. Add failure and `Cancel` cases.

- [ ] **Step 2: Run the focused Rust tests**

  Run: `cargo test -p nix-ninja persistent_builder -- --nocapture`

  Expected: external-server tests fail because the listener and ordinary-output dispatcher do not exist.

- [ ] **Step 3: Factor request-backed execution without changing relay behavior**

  Introduce an `ExternalBuildSpec` containing builder, args, environment, cwd, logical/physical store roots, sandbox/physical tmp roots, and scratch outputs. Make both JSON `manifest_command()` and socket `BuildRequest` conversion call one `prepare_external_execution(spec)` function. Preserve `.attr-*` store-prefix rewriting, `jitNativePath`, direct-vs-Bash selection, current directory, output capture, and executor counters.

- [ ] **Step 4: Implement the per-connection seqpacket server**

  Bind the configured path, accept connections concurrently, send `Hello { protocol: external-build-v1, execution_model: threaded-scratch }`, receive exactly one `Build` and two descriptors, validate request IDs/fields, send `Accepted`, write readiness/logs through the PTY, run/capture the existing execution, send raw POSIX wait status via `Completed`, and terminate the child process group on lifecycle `Cancel` or HUP.

- [ ] **Step 5: Run Rust tests and formatting**

  Run: `cargo test -p nix-ninja persistent_builder -- --nocapture`

  Run: `cargo fmt --all -- --check`

  Expected: protocol, success, failure, cancellation, and old submit/fork server tests pass; formatting is clean.

- [ ] **Step 6: Commit the Shinobi server changes**

  ```bash
  git add crates/nix-ninja/src/persistent_builder/external_server.rs \
    crates/nix-ninja/src/persistent_builder/mod.rs \
    crates/nix-ninja/src/persistent_builder/server.rs \
    crates/nix-ninja/src/jit.rs crates/nix-ninja/src/main.rs
  git commit -m 'prototype: serve scratch external builds over seqpacket'
  ```

### Task 4: Wire the transport switch and Chromium correctness fix

**Files:**
- Modify: `bench/tramp-vs-coord/harness/chromium-realw.sh`
- Modify: `bench/tramp-vs-coord/harness/chromium-grid-base.sh`
- Modify: `bench/tramp-vs-coord/harness/chromium-grid-chrome.sh`
- Modify: `bench/tramp-vs-coord/harness/chromium-tools.sh`
- Create: `bench/tramp-vs-coord/harness/test-socket-external-builder.sh`

**Interfaces:**
- Consumes: Nix socket-entry JSON and Shinobi `exec-serve` external socket.
- Produces: `EXTB_TRANSPORT=relay|socket`; generated overlay `tool_shadow` for `snapshot_blob.bin` on `generate_code_cache.py` actions.

- [ ] **Step 1: Add a failing harness smoke test**

  Source the harness in a temporary run directory, select `EXTB_TRANSPORT=socket`, and assert that generated `nix.conf` contains `socket`/`external-build-v1` and not `nn-forward`; select `relay` and assert the inverse. Assert invalid modes fail before session launch.

- [ ] **Step 2: Run the harness test**

  Run: `bash bench/tramp-vs-coord/harness/test-socket-external-builder.sh`

  Expected: failure because `EXTB_TRANSPORT` is not implemented.

- [ ] **Step 3: Implement transport selection and startup gating**

  For `relay`, preserve `program=nix-ninja,args=[external-forward,...]` and the stream listener. For `socket`, emit `socket=$RUN/exec-submit.sock,protocol=external-build-v1`, start the seqpacket listener before the daemon, wait until `test -S` succeeds, and fail clearly if it exits. Include mode and `JIT_CHUNK=0` in result banners. Do not spawn `nn-forward` in socket mode.

- [ ] **Step 4: Stage and overlay the hidden V8 startup blob**

  Add `snapshot_blob.bin` to the Chromium tool staging performed before the private-store session, seed its CA store path into the run store, and extend the `generate_code_cache.py` overlay with:

  ```toml
  [[rule_overlay.tool_shadow]]
  at = "snapshot_blob.bin"
  store_path = "/nix/store/<staged-snapshot-blob>"
  ```

  Verify the overlay self-check sees the staged path and that the edge view materializes the file at the build cwd. Keep the existing V8 runtime `LD_LIBRARY_PATH` overlay.

- [ ] **Step 5: Port only obvious LLVM-proven non-chunk levers**

  Compare `llvm-coordw.sh` with Chromium session setup and carry over any missing settings that are transport-independent and already validated there: persistent goal-resolution/result caches, lean external-builder manifests, fast rewrite, and equivalent daemon job counts. Record each adopted lever in the banner; do not enable chunking, change farm concurrency, or alter ZFS settings.

- [ ] **Step 6: Run harness tests and shell syntax checks**

  Run: `bash bench/tramp-vs-coord/harness/test-socket-external-builder.sh`

  Run: `bash -n bench/tramp-vs-coord/harness/chromium-realw.sh bench/tramp-vs-coord/harness/chromium-grid-base.sh bench/tramp-vs-coord/harness/chromium-grid-chrome.sh bench/tramp-vs-coord/harness/chromium-tools.sh`

  Expected: socket/relay assertions pass and all scripts parse.

- [ ] **Step 7: Commit the harness and overlay changes**

  ```bash
  git add bench/tramp-vs-coord/harness/chromium-realw.sh \
    bench/tramp-vs-coord/harness/chromium-grid-base.sh \
    bench/tramp-vs-coord/harness/chromium-grid-chrome.sh \
    bench/tramp-vs-coord/harness/chromium-tools.sh \
    bench/tramp-vs-coord/harness/test-socket-external-builder.sh
  git commit -m 'bench: run Chromium through socket external builder'
  ```

### Task 5: End-to-end verification and preserved Chromium retry

**Files:**
- Modify only if a test exposes a concrete defect in Tasks 1-4.
- Record runtime evidence in: `/home/jaen/Projects/scratchpad/test/chromium-grid-zfs/`

**Interfaces:**
- Consumes: built Nix daemon/client, built Shinobi executor, preserved 46,791-output state, private ZFS store.
- Produces: correct remaining Chromium outputs and transport timing/process evidence.

- [ ] **Step 1: Build the exact binaries used by the harness**

  Run the repository’s existing Nix build command for the daemon/client and `cargo build --release -p nix-ninja -p nn-forward`. Confirm the harness paths resolve to the new binaries.

- [ ] **Step 2: Run a tiny ordinary and floating-CA socket build**

  Start one Shinobi socket service, run independent trivial external-builder derivations concurrently, verify their final paths with `nix path-info --json`, and assert `pgrep -af nn-forward` finds no build relays. Then run a floating recursive SHA-256 output and verify its registered path/hash is Nix-computed.

- [ ] **Step 3: Exercise failure and recovery**

  Run a command that exits 7 and verify no scratch output is valid. Immediately run a success through the same service PID and verify registration succeeds.

- [ ] **Step 4: Confirm the V8 edge view before a long retry**

  Use the harness’s edge probe/dry-run facility for edge 46744 (or its regenerated equivalent) and verify `snapshot_blob.bin` resolves inside the isolated cwd and its staged store path is valid in the private store.

- [ ] **Step 5: Resume Chromium in socket, per-edge mode**

  Preserve the ZFS dataset and checkpoint; restart with `KEEP_STORE=1 EXTB_TRANSPORT=socket JIT_CHUNK=0`. Capture timestamped worker, daemon, and executor logs. Do not reset the 46,791 completed outputs.

- [ ] **Step 6: Monitor correctness and process behavior**

  During the run, sample compiler count, Nix build goals, executor threads, CPU, ZFS waits, and `nn-forward` count. Stop only for a new deterministic correctness failure, service death, invalid store output, or lack of forward progress—not for ordinary low-CPU dependency lulls.

- [ ] **Step 7: Verify completion**

  Require the worker pass to complete, all demanded outputs to be valid in the private store, no gate failures, and a successful no-op follow-up. Report resumed wall time, aggregate executor rate, number of remaining edges built, relay process count (zero), and any adopted LLVM levers.

---

## Self-review record

- Spec coverage: configuration, protocol reuse, two descriptors, readiness/logging, completion, cancellation, ordinary/CA outputs, relay A/B, concurrency, and Chromium retry each map to Tasks 1-5.
- Scope: retained-connection multiplexing, Nix-managed service lifecycle, `builder-rpc-v0`, and production hardening remain excluded.
- Type consistency: both languages use `BuildRequest`, `Accepted`, `Completed`, `Cancel`, raw POSIX wait status, one request ID, PTY first, lifecycle second.
- Placeholder scan: no deferred implementation steps are hidden inside the MVP tasks; explicitly deferred items are listed only in Global Constraints/self-review.
