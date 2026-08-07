# Pooled Submitted-Output Socket External Builder Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Build and measure an `external-build-v2` MVP that retains one Nix-to-Shinobi control connection and lets eligible single-output JIT edges register their CA output through their existing `builder-rpc-v0` socket.

**Architecture:** A `Worker`-owned C++ connection pool retains one seqpacket control connection per socket/protocol while every build keeps an independent PTY and lifecycle socket. Shinobi's resident executor admits multiple version-2 requests, executes them on request threads, and either writes ordinary scratch outputs or stages and submits exactly one `out` output through a shared builder-RPC runtime. Version 1 remains unchanged for the baseline.

**Tech Stack:** C++20, Nix libstore worker/derivation-goal internals, Unix `SOCK_SEQPACKET` descriptor passing, GoogleTest, Rust, Tokio/Harmonia builder RPC, Cargo tests, Bash benchmark harnesses, EXT4 test stores.

## Global Constraints

- This is a performance-reconnaissance MVP, not a stable or upstream-ready protocol.
- Preserve one derivation, one recursive SHA-256 CA identity, and one completion event per edge.
- `external-build-v1` remains a one-request-per-connection ordinary-output baseline.
- `external-build-v2` accepts only an empty output name or exactly `out`.
- Submitted mode supports only floating recursive SHA-256 CA derivations with one output named `out` and a `jitNativePath` request.
- Keep `builder-rpc-v0` restricted daemons per goal; do not share them between goals.
- Do not replay a request after any control-channel error.
- Control-channel loss must not cancel already accepted lifecycle sockets.
- Keep ready batching, chunking, and chain coalescing disabled in the performance cells.
- Use `JIT_CHUNK=0`, `NN_CHAIN_COALESCE=0`, `NN_READY_BATCH=0`, and `JIT_JOBS=24`.
- Use fresh EXT4 stores and EXT4 build scratch for every cold performance cell.
- Do not run full Chromium unless version 2 plus submitted outputs improves cold wall time by at least 15% on both the 1,280-edge `libbase` cone and the 2,956-edge Mojo cone.
- Preserve user-owned `.patched-deps/` in the Nix worktree.

## Repositories and Working Directories

- Nix: `/home/jaen/Projects/scratchpad/nix-slim-rebase`, branch `slim-on-master`.
- Shinobi: `/home/jaen/Projects/nix/shinobi`, branch `feat/extb-workers`.
- Commit changes in the repository that owns each file; never combine paths from both repositories in one commit.

## File Structure

### Nix

- `src/libstore/include/nix/store/build/socket-external-builder.hh`: public pool, per-request lease, aggregate statistics, and finish/cancel interfaces.
- `src/libstore/unix/build/socket-external-builder.cc`: retained connection state, handshake, admission accounting, request submission, reconnection, lifecycle completion, and timing counters.
- `src/libstore/include/nix/store/build/worker.hh`: lazy `Worker` ownership and accessor for the socket pool.
- `src/libstore/build/worker.cc`: lazy pool construction and one teardown summary.
- `src/libstore/include/nix/store/build/derivation-builder.hh`: protocol documentation and external-builder factory signature.
- `src/libstore/build/derivation-builder.cc`: accept both explicit socket protocol names.
- `src/libstore/build/derivation-building-goal.cc`: pass the owning worker's pool to the selected external builder.
- `src/libstore/unix/build/derivation-builder-impl.hh`: optional pointer used to attribute restricted-daemon and submitted-output phases.
- `src/libstore/unix/build/derivation-builder.cc`: time restricted-daemon setup and submitted-output validation/realisation registration.
- `src/libstore/unix/build/external-derivation-builder.cc`: construct ordinary versus submitted requests and submit through the worker pool.
- `src/libstore-tests/external-builder.cc`: protocol configuration tests.
- `src/libstore-tests/socket-external-builder.cc`: retained-connection, capacity, reconnection, no-replay, request-mode, and statistics tests.

### Shinobi

- `crates/nix-ninja/src/builder_rpc.rs`: measured NAR encoding, CA import, and output submission while preserving the existing simple API.
- `crates/nix-ninja/src/jit.rs`: submitted native-request preparation and JIT derivation invariants.
- `crates/nix-ninja/src/external_builder_server.rs`: version selection, multiplexed admission, request-local execution, submitted-output dispatch, and executor statistics.
- `bench/tramp-vs-coord/harness/_lib.sh`: pure configuration validation and socket external-builder config writer used by tests and real sessions.
- `bench/tramp-vs-coord/harness/chromium-realw.sh`: forward `EXTB_PROTOCOL`/`NN_EXTB_SUBMIT`, start the matching resident protocol, and enable aggregate statistics.
- `bench/tramp-vs-coord/harness/test-socket-external-builder-v2.sh`: fast configuration matrix tests.
- `bench/tramp-vs-coord/harness/socket-submit-functional.sh`: real restricted-daemon success, failure, cancellation, reuse, and CA-identity test.
- `bench/tramp-vs-coord/harness/socket-external-builder-cold-matrix.sh`: repeatable EXT4 libbase/Mojo cold benchmark matrix and gate.

---

### Task 1: Accept the Explicit Version-2 Configuration

**Files:**
- Modify: `src/libstore/build/derivation-builder.cc:8-43`
- Modify: `src/libstore/include/nix/store/build/derivation-builder.hh:230-247`
- Test: `src/libstore-tests/external-builder.cc`

**Interfaces:**
- Consumes: JSON field `protocol` on a socket-form `ExternalBuilder`.
- Produces: `ExternalBuilder::protocol` equal to either `external-build-v1` or `external-build-v2`; every other value remains invalid.

- [ ] **Step 1: Write the failing version-2 parser test**

Add a parameterized assertion beside `parsesSocketTransport`:

```cpp
TEST(ExternalBuilderConfig, parsesBothSocketProtocolVersions)
{
    for (auto protocol : {"external-build-v1", "external-build-v2"}) {
        auto text = fmt(
            R"({"systems":["x86_64-linux"],"socket":"/tmp/nix-external-builder.sock","protocol":"%s"})",
            protocol);
        auto builder = nlohmann::json::parse(text).get<ExternalBuilder>();
        EXPECT_EQ(builder.protocol, protocol);
        EXPECT_EQ(nlohmann::json(builder)["protocol"], protocol);
    }
}
```

Keep `unknown` in `rejectsInvalidSocketTransport` so the negative case remains explicit.

- [ ] **Step 2: Run the focused test and verify version 2 fails**

Run:

```bash
nix develop -c meson test -C build nix-store-tests \
  --test-args='--gtest_filter=ExternalBuilderConfig*' --print-errorlogs
```

Expected: `parsesBothSocketProtocolVersions` fails because the JSON parser rejects `external-build-v2`.

- [ ] **Step 3: Admit exactly the two protocol literals**

Replace the single-version condition with:

```cpp
if (protocol != "external-build-v1" && protocol != "external-build-v2")
    throw Error(
        "external builder socket protocol must be 'external-build-v1' or 'external-build-v2'");
```

Update `ExternalBuilder::socket` documentation to name both private prototype versions and state that version 1 is one-shot while version 2 retains the control connection.

- [ ] **Step 4: Run the focused test and formatter**

Run:

```bash
nix develop -c meson test -C build nix-store-tests \
  --test-args='--gtest_filter=ExternalBuilderConfig*' --print-errorlogs
nix develop -c treefmt \
  src/libstore/build/derivation-builder.cc \
  src/libstore/include/nix/store/build/derivation-builder.hh \
  src/libstore-tests/external-builder.cc
```

Expected: all `ExternalBuilderConfig` tests pass; formatting makes no semantic changes.

- [ ] **Step 5: Commit the Nix configuration change**

```bash
git add src/libstore/build/derivation-builder.cc \
  src/libstore/include/nix/store/build/derivation-builder.hh \
  src/libstore-tests/external-builder.cc
git commit -m "libstore: accept pooled socket builder protocol"
```

### Task 2: Implement the Retained C++ Control-Connection Pool

**Files:**
- Modify: `src/libstore/include/nix/store/build/socket-external-builder.hh`
- Modify: `src/libstore/unix/build/socket-external-builder.cc`
- Test: `src/libstore-tests/socket-external-builder.cc`

**Interfaces:**
- Consumes: `SocketExternalBuilderPool::submit(path, protocol, request, pty)` where the caller leaves `request.requestId` at zero.
- Produces: `SocketExternalBuild { requestId, lifecycle, lease }`; the lease accounts for one accepted version-2 request until finish, cancellation, or destruction.
- Produces: `SocketExternalBuilderStatsSnapshot SocketExternalBuilderPool::snapshot() const`.

- [ ] **Step 1: Write failing tests for reuse, capacity, reconnection, and request modes**

Add these GoogleTest cases using the existing `SocketPath`, `listenSeqPacket`, PTY, and protocol helpers:

```cpp
TEST(SocketExternalBuilderPool, reusesOneVersion2HandshakeForTwoRequests)
{
    SocketPath socketPath;
    auto listener = listenSeqPacket(socketPath.path);
    std::atomic<unsigned> accepts{0};
    std::thread server{[&] {
        AutoCloseFD control{accept4(listener.get(), nullptr, nullptr, SOCK_CLOEXEC)};
        ++accepts;
        sendPersistentBuilderMessage(
            control.get(),
            PersistentBuilderHello{
                .protocol = "external-build-v2",
                .executionModel = "threaded-submit",
                .maxParallelRequests = 2,
            });
        std::array<AutoCloseFD, 2> lifecycles;
        std::array<uint64_t, 2> ids;
        for (size_t i = 0; i < 2; ++i) {
            auto received = recvPersistentBuilderMessage(control.get());
            ASSERT_EQ(received.descriptors.size(), 2);
            auto * build = std::get_if<PersistentBuildRequest>(&received.message);
            ASSERT_NE(build, nullptr);
            ids[i] = build->requestId;
            lifecycles[i] = std::move(received.descriptors[1]);
            sendPersistentBuilderMessage(control.get(), PersistentBuildAccepted{.requestId = ids[i]});
        }
        sendPersistentBuilderMessage(
            lifecycles[1].get(), PersistentBuildCompleted{.requestId = ids[1], .exitStatus = 0});
        sendPersistentBuilderMessage(
            lifecycles[0].get(), PersistentBuildCompleted{.requestId = ids[0], .exitStatus = 0});
    }};

    SocketExternalBuilderPool pool;
    AutoCloseFD pty{open("/dev/null", O_WRONLY | O_CLOEXEC)};
    auto first = request(0);
    first.outputName.clear();
    auto second = first;
    auto build1 = pool.submit(socketPath.path, "external-build-v2", std::move(first), pty.get());
    auto build2 = pool.submit(socketPath.path, "external-build-v2", std::move(second), pty.get());
    EXPECT_EQ(finishSocketExternalBuild(std::move(build2)).exitStatus, 0);
    EXPECT_EQ(finishSocketExternalBuild(std::move(build1)).exitStatus, 0);
    server.join();
    EXPECT_EQ(accepts, 1);
    auto stats = pool.snapshot();
    EXPECT_EQ(stats.connections, 1);
    EXPECT_EQ(stats.handshakes, 1);
    EXPECT_EQ(stats.requests, 2);
}
```

Add three more cases with these exact assertions:

```cpp
TEST(SocketExternalBuilderPool, rejectsASecondRequestAtAdvertisedCapacity);
// Hello.maxParallelRequests = 1; keep request 1 active; request 2 throws
// PersistentBuilderProtocolError before another Build packet is sent.

TEST(SocketExternalBuilderPool, reconnectsWithoutReplayingTheFailedRequest);
// Connection 1 accepts request A and then closes its control FD. The next
// submit fails once, connection 2 accepts request C, and the server observes
// IDs A and C exactly once each. stats.reconnects == 1.

TEST(SocketExternalBuilderPool, validatesOutputModeBeforeConnecting);
// v1 + outputName="out" throws; v2 + outputName="other" throws; v2 with
// empty outputName and v2 with outputName="out" reach the fake listener.
```

- [ ] **Step 2: Run the pool tests and verify they fail to compile**

Run:

```bash
nix develop -c meson test -C build nix-store-tests \
  --test-args='--gtest_filter=SocketExternalBuilderPool*' --print-errorlogs
```

Expected: compilation fails because `SocketExternalBuilderPool` and its statistics snapshot do not exist.

- [ ] **Step 3: Declare the pool, lease, and statistics API**

Add this public shape alongside the existing version-1 `submitSocketExternalBuild()` compatibility function and the existing finish/cancel names:

```cpp
struct SocketExternalBuilderLease;
struct SocketExternalBuilderPoolState;

struct SocketExternalBuilderStatsSnapshot
{
    uint64_t connections = 0;
    uint64_t handshakes = 0;
    uint64_t requests = 0;
    uint64_t reconnects = 0;
    uint64_t protocolFailures = 0;
    uint64_t connectHelloNs = 0;
    uint64_t submitAcceptedNs = 0;
    uint64_t restrictedDaemonSetupNs = 0;
    uint64_t submittedOutputCheckNs = 0;
    uint64_t realisationRegistrationNs = 0;
};

struct SocketExternalBuild
{
    uint64_t requestId;
    AutoCloseFD lifecycle;
    std::shared_ptr<SocketExternalBuilderLease> lease;
};

class SocketExternalBuilderPool
{
    std::shared_ptr<SocketExternalBuilderPoolState> state;

public:
    SocketExternalBuilderPool();
    ~SocketExternalBuilderPool();

    SocketExternalBuild submit(
        const std::filesystem::path & socketPath,
        std::string_view protocol,
        PersistentBuildRequest request,
        Descriptor pty);

    SocketExternalBuilderStatsSnapshot snapshot() const;
    void recordRestrictedDaemonSetup(std::chrono::nanoseconds elapsed);
    void recordSubmittedOutputCheck(std::chrono::nanoseconds elapsed);
    void recordRealisationRegistration(std::chrono::nanoseconds elapsed);
};
```

Add `<chrono>`, `<memory>`, and `<string_view>` includes explicitly.

Keep `submitSocketExternalBuild()` implemented as the current one-shot version-1 path so this task compiles independently. `SocketExternalBuilderPool::submit()` may call it for version 1 after assigning the request ID; Task 3 moves production callers to the pool.

- [ ] **Step 4: Implement endpoint state and admission accounting**

In the `.cc` file, define one state entry per `(socketPath, protocol)`:

```cpp
struct EndpointKey
{
    std::filesystem::path socketPath;
    std::string protocol;
    auto operator<=>(const EndpointKey &) const = default;
};

struct EndpointState
{
    AutoCloseFD control;
    uint64_t capacity = 0;
    uint64_t active = 0;
    bool connectedBefore = false;
};

struct SocketExternalBuilderPoolState
{
    std::mutex mutex;
    std::map<EndpointKey, std::shared_ptr<EndpointState>> endpoints;
    uint64_t nextRequestId = 1;
    SocketExternalBuilderStatsSnapshot stats;
};

struct SocketExternalBuilderLease
{
    std::shared_ptr<SocketExternalBuilderPoolState> pool;
    std::shared_ptr<EndpointState> endpoint;

    ~SocketExternalBuilderLease()
    {
        std::lock_guard lock(pool->mutex);
        assert(endpoint->active > 0);
        --endpoint->active;
    }
};
```

Keep `SocketExternalBuilderPoolState` opaque in the public header and define it only in the Unix implementation. Do not replace the request lease with a global counter.

Implement `submit()` with this order:

1. reject nonzero caller request IDs;
2. reject version 1 with a nonempty output name;
3. reject version 2 unless the output name is empty or `out`;
4. allocate a monotonically increasing nonzero ID under the mutex;
5. for version 1, execute the existing connect/Hello/Build/Accepted flow and close control after acceptance;
6. for version 2, lazily connect, require `protocol=external-build-v2`, `executionModel=threaded-submit`, and positive capacity;
7. reject when `active == capacity` before sending `Build`;
8. send one `Build` with PTY and lifecycle descriptors and read its matching reply while holding only the pool mutex;
9. increment `active` only after matching `Accepted` and attach a lease;
10. on connect, handshake, send, or reply failure, close only the endpoint control FD, increment `protocolFailures`, and rethrow without resending;
11. on the next call, reconnect the same endpoint and increment `reconnects` when `connectedBefore` is true.

Keep accepted lifecycle sockets outside the pool mutex. `finishSocketExternalBuild()` and `cancelSocketExternalBuild()` consume the handle, so destroying its lease releases capacity even when completion decoding throws.

- [ ] **Step 5: Run the pool tests**

Run:

```bash
nix develop -c meson test -C build nix-store-tests \
  --test-args='--gtest_filter=SocketExternalBuilder*:SocketExternalBuilderPool*' \
  --print-errorlogs
```

Expected: the original version-1 success/cancel/wrong-Hello cases and every new pool case pass.

- [ ] **Step 6: Format and commit the standalone pool**

```bash
nix develop -c treefmt \
  src/libstore/include/nix/store/build/socket-external-builder.hh \
  src/libstore/unix/build/socket-external-builder.cc \
  src/libstore-tests/socket-external-builder.cc
git add src/libstore/include/nix/store/build/socket-external-builder.hh \
  src/libstore/unix/build/socket-external-builder.cc \
  src/libstore-tests/socket-external-builder.cc
git commit -m "libstore: pool socket external builder connections"
```

### Task 3: Make the Pool Worker-Owned and Use It for Ordinary Builds

**Files:**
- Modify: `src/libstore/include/nix/store/build/worker.hh:113-290`
- Modify: `src/libstore/build/worker.cc:21-60`
- Modify: `src/libstore/include/nix/store/build/derivation-builder.hh:266-280`
- Modify: `src/libstore/build/derivation-building-goal.cc:1005-1020`
- Modify: `src/libstore/unix/build/external-derivation-builder.cc:12-105`
- Test: `src/libstore-tests/socket-external-builder.cc`

**Interfaces:**
- Consumes: `Worker::getSocketExternalBuilderPool()`.
- Produces: one lazily allocated `SocketExternalBuilderPool` for all external derivation builders owned by that `Worker`.
- Produces: version-2 ordinary requests with empty `outputName` and unchanged `scratchOutputs`.

- [ ] **Step 1: Add a failing worker-lifetime regression assertion**

Extend the retained-connection test so the same pool is used by two request-producing helper calls and assert the snapshot only records one handshake. This assertion fails if integration constructs a pool per builder:

```cpp
EXPECT_EQ(pool.snapshot().handshakes, 1);
EXPECT_EQ(pool.snapshot().requests, 2);
```

The transport unit test remains the lifetime oracle; the Worker task must pass the same pool reference rather than wrapping it in another object.

- [ ] **Step 2: Add lazy Worker ownership**

Forward-declare `class SocketExternalBuilderPool;` and add:

```cpp
private:
    std::unique_ptr<SocketExternalBuilderPool> socketExternalBuilderPool_;

public:
    SocketExternalBuilderPool & getSocketExternalBuilderPool();
```

Define the accessor in `worker.cc` after including the pool header:

```cpp
SocketExternalBuilderPool & Worker::getSocketExternalBuilderPool()
{
    if (!socketExternalBuilderPool_)
        socketExternalBuilderPool_ = std::make_unique<SocketExternalBuilderPool>();
    return *socketExternalBuilderPool_;
}
```

Lazy construction is required because restricted builder-RPC connections construct fresh `Worker` objects; those workers must not print empty socket-builder summaries.

- [ ] **Step 3: Pass the pool through the external-builder factory**

Change the factory signature to:

```cpp
DerivationBuilderUnique makeExternalDerivationBuilder(
    LocalStore & store,
    std::shared_ptr<DerivationBuilderCallbacks> miscMethods,
    DerivationBuilderParams params,
    const ExternalBuilder & handler,
    SocketExternalBuilderPool & socketPool);
```

Add `class SocketExternalBuilderPool;` beside the other forward declarations in `derivation-builder.hh`.

At the call site pass `worker.getSocketExternalBuilderPool()`. Store a reference in `ExternalDerivationBuilder` and replace the static request ID plus free submission call with:

```cpp
PersistentBuildRequest request{
    .requestId = 0,
    .derivationName = drv.name,
    .outputName = "",
    .argv = {drv.builder},
    .environment = {},
    .cwd = tmpDir.native(),
    .inputPaths = {},
    .scratchOutputs = {},
    .topTmpDir = topTmpDir.native(),
    .tmpDirInSandbox = tmpDirInSandbox().native(),
    .storeDir = store.storeDir,
    .realStoreDir = store.config->realStoreDir.get().string(),
    .system = drv.platform,
};
socketExternalBuild = socketPool.submit(
    externalBuilder.socket, externalBuilder.protocol, std::move(request), slave.get());
```

Retain the existing argument/environment/path rewrite loops and the existing PTY setup around this construction.

- [ ] **Step 4: Compile and run both ordinary transport suites**

Run:

```bash
nix develop -c meson compile -C build nix nix-daemon nix-store-tests
nix develop -c meson test -C build nix-store-tests \
  --test-args='--gtest_filter=ExternalBuilderConfig*:SocketExternalBuilder*' \
  --print-errorlogs
```

Expected: compilation succeeds and version 1 plus pooled version 2 unit tests pass.

- [ ] **Step 5: Format and commit the Worker integration**

```bash
nix develop -c treefmt \
  src/libstore/include/nix/store/build/worker.hh \
  src/libstore/build/worker.cc \
  src/libstore/include/nix/store/build/derivation-builder.hh \
  src/libstore/build/derivation-building-goal.cc \
  src/libstore/unix/build/external-derivation-builder.cc
git add src/libstore/include/nix/store/build/worker.hh \
  src/libstore/build/worker.cc \
  src/libstore/include/nix/store/build/derivation-builder.hh \
  src/libstore/build/derivation-building-goal.cc \
  src/libstore/unix/build/external-derivation-builder.cc
git commit -m "libstore: share socket builder pool per worker"
```

### Task 4: Multiplex Ordinary Requests in the Resident Rust Executor

**Files:**
- Modify: `crates/nix-ninja/src/external_builder_server.rs`
- Test: `crates/nix-ninja/src/external_builder_server.rs`

**Interfaces:**
- Consumes: `NN_EXEC_PROTOCOL`, defaulting to `external-build-v1`.
- Produces: version-2 `Hello { execution_model: threaded-submit }`, a multi-request receive loop, and request-local completion threads.
- Preserves: version-1 one-request connection behavior and ordinary native execution/capture.

- [ ] **Step 1: Write failing multiplexing and isolation tests**

Add a pure protocol parser and these test cases:

```rust
#[test]
fn protocol_defaults_to_v1_and_accepts_only_two_literals() {
    assert_eq!(SocketProtocol::parse(None).unwrap(), SocketProtocol::V1);
    assert_eq!(SocketProtocol::parse(Some(b"external-build-v1")).unwrap(), SocketProtocol::V1);
    assert_eq!(SocketProtocol::parse(Some(b"external-build-v2")).unwrap(), SocketProtocol::V2);
    assert!(SocketProtocol::parse(Some(b"submit-v1")).is_err());
}

#[test]
fn v2_accepts_two_requests_on_one_control_connection_and_completes_out_of_order() {
    // Request 51 sleeps for 150 ms and request 52 writes immediately. Send both
    // Build packets before reading either lifecycle completion. Assert both
    // Accepted replies use the matching ID and lifecycle 52 completes first.
}

#[test]
fn v2_cancellation_is_request_local() {
    // Start two 30-second sleeps, cancel ID 61, and assert ID 61 reports SIGKILL
    // while ID 62 remains live until its own Cancel and then reports SIGKILL.
}

#[test]
fn v2_control_eof_does_not_cancel_accepted_request() {
    // Accept one request, drop the client control FD, and assert its lifecycle
    // still reports successful completion.
}
```

Use the existing `socket_pair`, `pty_pair`, `request`, `recv_message`, and `send_message` helpers. No filesystem listener is needed for these request-loop tests.

- [ ] **Step 2: Run the tests and verify the version-2 cases fail**

Run:

```bash
cargo test -p nix-ninja external_builder_server --no-default-features
```

Expected: the new cases fail because the handler advertises version 1, receives once, and executes synchronously.

- [ ] **Step 3: Add explicit protocol and service state types**

Add:

```rust
#[derive(Clone, Copy, Debug, Eq, PartialEq)]
enum SocketProtocol {
    V1,
    V2,
}

impl SocketProtocol {
    fn parse(value: Option<&[u8]>) -> anyhow::Result<Self> {
        match value.unwrap_or(b"external-build-v1") {
            b"external-build-v1" => Ok(Self::V1),
            b"external-build-v2" => Ok(Self::V2),
            other => bail!("unsupported external builder protocol {:?}", String::from_utf8_lossy(other)),
        }
    }

    fn wire_name(self) -> &'static [u8] {
        match self {
            Self::V1 => b"external-build-v1",
            Self::V2 => b"external-build-v2",
        }
    }
}

struct ServerState {
    started:      Arc<Instant>,
    stats:        Arc<ExecutorStats>,
    active:       std::sync::atomic::AtomicU64,
    max_parallel: u64,
}

impl ServerState {
    fn try_acquire(&self) -> bool {
        self.active
            .fetch_update(Ordering::AcqRel, Ordering::Acquire, |active| {
                (active < self.max_parallel).then_some(active + 1)
            })
            .is_ok()
    }

    fn release(&self) {
        let previous = self.active.fetch_sub(1, Ordering::AcqRel);
        assert!(previous > 0);
    }
}

struct ActiveRequestGuard(Arc<ServerState>);

impl ActiveRequestGuard {
    fn try_new(state: Arc<ServerState>) -> Option<Self> {
        state.try_acquire().then_some(Self(state))
    }
}

impl Drop for ActiveRequestGuard {
    fn drop(&mut self) {
        self.0.release();
    }
}
```

Set `max_parallel` once from `available_parallelism()`. It is a global admission count for version 2, not one capacity per control connection.

- [ ] **Step 4: Split request preparation from execution and add the version-2 receive loop**

Create these exact functions:

```rust
fn prepare_ordinary_request(
    request: BuildRequest,
    descriptors: Vec<OwnedFd>,
) -> anyhow::Result<PreparedOrdinaryRequest>;

fn complete_prepared_request(
    request: PreparedOrdinaryRequest,
    state: Arc<ServerState>,
    admission: ActiveRequestGuard,
);

fn handle_v1_connection(control: OwnedFd, state: Arc<ServerState>) -> anyhow::Result<()>;

fn handle_v2_connection(control: OwnedFd, state: Arc<ServerState>) -> anyhow::Result<()>;
```

`PreparedOrdinaryRequest` owns `request_id`, `ManifestExecution`, working directory, PTY, and lifecycle. `prepare_ordinary_request` requires an empty output name and preserves the current descriptor validation plus `external_request_command()` behavior.

The version-2 loop must perform the following sequence for every packet:

```rust
loop {
    let ReceivedMessage { message, descriptors } = match recv_message(control.as_raw_fd()) {
        Ok(message) => message,
        Err(error) if error.root_cause().downcast_ref::<io::Error>().is_some_and(|e| {
            matches!(e.kind(), io::ErrorKind::UnexpectedEof | io::ErrorKind::ConnectionReset)
        }) => return Ok(()),
        Err(error) => return Err(error),
    };
    let Message::Build(request) = message else {
        bail!("unexpected external-build-v2 control message: {message:?}");
    };
    let request_id = request.request_id;
    let prepared = match prepare_ordinary_request(request, descriptors) {
        Ok(prepared) => prepared,
        Err(error) => {
            send_control_error(control.as_raw_fd(), request_id, error);
            continue;
        },
    };
    let Some(admission) = ActiveRequestGuard::try_new(state.clone()) else {
        send_control_error(control.as_raw_fd(), request_id, anyhow::anyhow!("external-build-v2 capacity exhausted"));
        continue;
    };
    send_message(control.as_raw_fd(), &Message::Accepted(BuildAccepted { request_id }), &[])?;
    let state_for_request = state.clone();
    std::thread::Builder::new()
        .name(format!("external-build-{request_id}"))
        .spawn(move || complete_prepared_request(prepared, state_for_request, admission))
        .context("spawn external-build-v2 request")?;
}
```

`ActiveRequestGuard::try_new` calls the atomic `try_acquire`; its `Drop` calls `release`. `complete_prepared_request` owns this guard, so capacity is released even when execution or completion sending fails. If `Accepted` sending or thread creation fails, the guard remains in the connection handler and releases there. Only the connection handler writes `Accepted`/`Error` replies. Request threads never write the control socket.

Keep `handle_v1_connection` semantically identical to the current `handle_connection`: one Hello, one Build, one Accepted, synchronous execution, one lifecycle completion.

- [ ] **Step 5: Select the protocol once in `run()`**

Read the environment before accepting connections:

```rust
let protocol = SocketProtocol::parse(std::env::var_os("NN_EXEC_PROTOCOL").as_deref().map(OsStr::as_encoded_bytes))?;
```

Clone the `Arc<ServerState>` into each connection thread and dispatch to the matching handler. Log the selected wire name in the listener banner.

- [ ] **Step 6: Run Rust tests and lint the touched crate**

Run:

```bash
cargo test -p nix-ninja external_builder_server --no-default-features
cargo clippy -p nix-ninja --no-default-features --tests -- -D warnings
```

Expected: original version-1 tests and all version-2 concurrency/isolation tests pass; Clippy reports no warnings.

- [ ] **Step 7: Commit the ordinary version-2 executor**

```bash
git add crates/nix-ninja/src/external_builder_server.rs
git commit -m "feat(exec): multiplex socket external builds"
```

### Task 5: Enable Submitted Socket Requests in Nix and Attribute Their Cost

**Files:**
- Modify: `src/libstore/include/nix/store/build/socket-external-builder.hh`
- Modify: `src/libstore/unix/build/socket-external-builder.cc`
- Modify: `src/libstore/unix/build/derivation-builder-impl.hh:28-45`
- Modify: `src/libstore/unix/build/derivation-builder.cc:600-660, 945-1015, 1903-1965`
- Modify: `src/libstore/unix/build/external-derivation-builder.cc:42-105`
- Modify: `src/libstore/build/worker.cc:47-60`
- Test: `src/libstore-tests/socket-external-builder.cc`

**Interfaces:**
- Consumes: `usingSubmitted == true` and configured protocol `external-build-v2`.
- Produces: a request with `outputName="out"`, no ordinary scratch outputs, the mapped `NIX_REMOTE` environment entry, and all existing JIT manifest fields.
- Produces: one worker-teardown line gated by `NIX_PROTO_EXTB_SOCKET_STATS=1`.

- [ ] **Step 1: Write failing statistics and submitted-mode tests**

Add direct counter coverage:

```cpp
TEST(SocketExternalBuilderPool, recordsSubmittedGoalPhases)
{
    SocketExternalBuilderPool pool;
    pool.recordRestrictedDaemonSetup(std::chrono::nanoseconds{11});
    pool.recordSubmittedOutputCheck(std::chrono::nanoseconds{13});
    pool.recordRealisationRegistration(std::chrono::nanoseconds{17});
    auto stats = pool.snapshot();
    EXPECT_EQ(stats.restrictedDaemonSetupNs, 11);
    EXPECT_EQ(stats.submittedOutputCheckNs, 13);
    EXPECT_EQ(stats.realisationRegistrationNs, 17);
}
```

Extend `validatesOutputModeBeforeConnecting` to assert version 1 rejects `out`, version 2 accepts `out`, and version 2 rejects every nonempty value other than `out`.

- [ ] **Step 2: Run the focused tests and verify the timing test fails**

```bash
nix develop -c meson test -C build nix-store-tests \
  --test-args='--gtest_filter=SocketExternalBuilderPool*' --print-errorlogs
```

Expected: `recordsSubmittedGoalPhases` fails until the record methods update the pool snapshot.

- [ ] **Step 3: Construct submitted requests only for version 2**

Replace the existing unconditional rejection with these exact invariants before request construction:

```cpp
if (usingSubmitted && externalBuilder.protocol != "external-build-v2")
    throw Error("builder-rpc-v0 socket external builds require external-build-v2");
if (usingSubmitted && (drv.outputs.size() != 1 || !drv.outputs.contains("out")))
    throw Error("socket submitted builds require exactly one output named 'out'");
```

Set the request field with:

```cpp
.outputName = usingSubmitted ? "out" : "",
```

Populate `scratchOutputs` only when `!usingSubmitted`. Keep every environment value, including `NIX_REMOTE` and `jitNativePath`, in the request. Do not synthesize an `out` environment value on the Nix side.

- [ ] **Step 4: Attach the pool to the derivation builder's timing path**

Add this protected member:

```cpp
SocketExternalBuilderPool * socketExternalBuilderPool = nullptr;
```

Set it from `ExternalDerivationBuilder`'s constructor:

```cpp
socketExternalBuilderPool = &socketPool;
```

In `startDaemon()`, measure the complete setup only for submitted external builds:

```cpp
auto started = std::chrono::steady_clock::now();
auto record = Finally([&] {
    if (usingSubmitted && socketExternalBuilderPool)
        socketExternalBuilderPool->recordRestrictedDaemonSetup(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - started));
});
```

In `checkSubmittedOutputs()`, measure the full method with `recordSubmittedOutputCheck`. Around each `store.registerDrvOutput(realisation, NoCheckSigs)` call, measure only that call and add it through `recordRealisationRegistration`. The total check counter intentionally includes the registration subphase; the separate counter makes the subphase visible.

- [ ] **Step 5: Implement the aggregate Worker summary**

Add `SocketExternalBuilderPool::logSummary()` and call it from `Worker::~Worker()` only when the lazy pool exists and `NIX_PROTO_EXTB_SOCKET_STATS=1`. Emit one line with stable field names:

```text
socket external builder: connections=N handshakes=N requests=N reconnects=N protocol-failures=N connect-hello-ms=N submit-accepted-ms=N restricted-daemon-ms=N submitted-check-ms=N realisation-registration-ms=N
```

Use integer milliseconds derived from nanosecond totals. Do not emit per-edge timing lines.

- [ ] **Step 6: Run unit and existing submitted-output functional suites**

```bash
nix develop -c meson compile -C build nix nix-daemon nix-store-tests
nix develop -c meson test -C build nix-store-tests \
  --test-args='--gtest_filter=SocketExternalBuilder*' --print-errorlogs
nix develop -c meson test -C build --suite dyn-drv --print-errorlogs
```

Expected: all socket unit tests pass; the pre-existing `builder-rpc-v0` success/failure/reference cases remain green.

- [ ] **Step 7: Format and commit Nix submitted-mode support**

```bash
nix develop -c treefmt \
  src/libstore/include/nix/store/build/socket-external-builder.hh \
  src/libstore/unix/build/socket-external-builder.cc \
  src/libstore/unix/build/derivation-builder-impl.hh \
  src/libstore/unix/build/derivation-builder.cc \
  src/libstore/unix/build/external-derivation-builder.cc \
  src/libstore/build/worker.cc \
  src/libstore-tests/socket-external-builder.cc
git add src/libstore/include/nix/store/build/socket-external-builder.hh \
  src/libstore/unix/build/socket-external-builder.cc \
  src/libstore/unix/build/derivation-builder-impl.hh \
  src/libstore/unix/build/derivation-builder.cc \
  src/libstore/unix/build/external-derivation-builder.cc \
  src/libstore/build/worker.cc \
  src/libstore-tests/socket-external-builder.cc
git commit -m "libstore: submit CA outputs from socket builders"
```

### Task 6: Stage, Import, and Submit Native Outputs in Shinobi

**Files:**
- Modify: `crates/nix-ninja/src/builder_rpc.rs`
- Modify: `crates/nix-ninja/src/jit.rs:10511-10680`
- Modify: `crates/nix-ninja/src/external_builder_server.rs`
- Test: the test modules in all three files

**Interfaces:**
- Consumes: version-2 `BuildRequest` with `output_name == b"out"`, empty `scratch_outputs`, `jitNativePath`, and `NIX_REMOTE=unix:///build/.nix-socket`.
- Produces: `OutputSubmissionMetrics` and a successful lifecycle completion only after `AddToStoreScanning` and `SubmitOutput` succeed.
- Produces: mapped physical restricted-daemon path, request-private staging output, and aggregate submitted-output executor statistics.

- [ ] **Step 1: Write failing measured builder-RPC tests**

Add these public result types:

```rust
#[derive(Clone, Copy, Debug, Default, Eq, PartialEq)]
pub struct OutputSubmissionMetrics {
    pub nar_encode_ns:     u64,
    pub nar_bytes:         u64,
    pub add_to_store_ns:   u64,
    pub submit_output_ns:  u64,
}

pub struct OutputSubmissionOutcome {
    pub path:    StorePath,
    pub metrics: OutputSubmissionMetrics,
}
```

Add a test beside the existing fake registrar tests:

```rust
#[test]
fn measured_submission_reports_nar_size_and_each_phase() {
    let staging = staging_directory("measured");
    let registrar = FakeRegistrar {
        delay: std::time::Duration::from_millis(1),
        ..FakeRegistrar::default()
    };
    let (_path, metrics) = import_and_submit_measured_with(&request(&staging.0), &registrar).unwrap();
    assert!(metrics.nar_bytes > 0);
    assert!(metrics.nar_encode_ns > 0);
    assert!(metrics.add_to_store_ns > 0);
    assert!(metrics.submit_output_ns > 0);
}
```

Add `delay: Duration` to `FakeRegistrar`, default it to zero, and sleep for that duration at the start of both registrar methods. This makes the positive timing assertions deterministic. Keep the existing exact call-order, add-failure, and submit-failure assertions.

- [ ] **Step 2: Write failing submitted-request preparation tests**

In `jit.rs`, construct a request whose canonical paths are `/build` and whose physical top is the test directory. Assert:

```rust
let submitted = external_submitted_request_command(&request).unwrap();
assert_eq!(submitted.remote, top.join(".nix-socket"));
assert_eq!(submitted.staging_path, top.join("submitted-out"));
```

Add rejection tests for missing `jitNativePath`, nonempty `scratch_outputs`, a generic command request, a native batch request, and output names `b""` and `b"other"`.

Add a direct mapping assertion that `unix:///build/.nix-socket` becomes `unix://<physical-top>/.nix-socket`; ordinary strings containing `/build` away from their prefix remain unchanged.

- [ ] **Step 3: Run focused Rust tests and verify both APIs are absent**

```bash
cargo test -p nix-ninja builder_rpc --no-default-features
cargo test -p nix-ninja external_submitted_request --no-default-features
```

Expected: compilation fails because measured submission and submitted request preparation are not implemented.

- [ ] **Step 4: Measure NAR encoding and both builder-RPC calls**

Implement a generic internal function with this signature:

```rust
fn import_and_submit_measured_with<R: OutputRegistrar>(
    request: &OutputSubmission,
    registrar: &R,
) -> anyhow::Result<(R::Path, OutputSubmissionMetrics)>;
```

Measure `encode_nar`, `add_recursive_sha256`, and `submit` with separate `Instant`s; set `nar_bytes` from the encoded vector length before moving it. Preserve the existing operation order and failure short-circuiting.

Expose:

```rust
pub fn import_and_submit_measured(
    &self,
    request: &OutputSubmission,
) -> anyhow::Result<OutputSubmissionOutcome>;
```

Keep `BuilderRpcRuntime::import_and_submit()` as a compatibility wrapper returning only `.path`, so `build_edge.rs` and the restored `submit-v1` server do not need semantic changes.

- [ ] **Step 5: Prepare a submitted native request and fix URI path mapping**

Add:

```rust
pub(crate) struct SubmittedNativeExecution {
    pub(crate) execution:    JitNativeExecution,
    pub(crate) remote:       PathBuf,
    pub(crate) staging_path: PathBuf,
}

pub(crate) fn external_submitted_request_command(
    request: &BuildRequest,
) -> Result<SubmittedNativeExecution>;
```

The function must require output `out`, no scratch outputs, exactly one `jitNativePath`, and a nonempty `NIX_REMOTE`. It clones the request, inserts `out=<topTmpDir>/submitted-out` only for internal native preparation, calls `external_request_command()`, accepts only `ManifestExecution::Native`, strips `unix://` from mapped `NIX_REMOTE`, and returns the physical remote path.

Extend the temp-path mapper so the URI carrier is handled explicitly:

```rust
let map_tmp = |value: &str| {
    if let Some(path) = value.strip_prefix("unix://") {
        if !ts.is_empty() && path.starts_with(&ts) {
            return format!("unix://{td}{}", &path[ts.len() ..]);
        }
    }
    if !ts.is_empty() && value.starts_with(&ts) {
        return format!("{td}{}", &value[ts.len() ..]);
    }
    value.to_string()
};
```

Apply store-prefix mapping after this temp mapping, as the ordinary path already does.

- [ ] **Step 6: Add a submission closure and submitted execution mode to the server**

Define:

```rust
type SubmitOutput = Arc<
    dyn Fn(&OutputSubmission) -> anyhow::Result<OutputSubmissionMetrics> + Send + Sync,
>;

enum PreparedOutputMode {
    Ordinary,
    Submitted {
        remote: PathBuf,
        store_name: String,
        staging_path: PathBuf,
    },
}
```

The production closure captures one `Arc<BuilderRpcRuntime>` owned by the service and returns `runtime.import_and_submit_measured(request).map(|outcome| outcome.metrics)`.

Version 2 selects the mode from `output_name`; version 1 continues to require empty output. For submitted mode, derive `store_name` from UTF-8 `derivation_name` and require it to be nonempty.

After a successful native command and capture, perform these operations before successful `Completed`:

```rust
ensure_request_not_cancelled(lifecycle.as_raw_fd(), request_id)?;
let metrics = (submit_output)(&OutputSubmission {
    remote,
    store_name,
    output_name: "out".to_owned(),
    staging_path,
})?;
ensure_request_not_cancelled(lifecycle.as_raw_fd(), request_id)?;
stats.record_submission(metrics, true);
```

Implement `ensure_request_not_cancelled(lifecycle, request_id) -> anyhow::Result<()>` as a zero-timeout poll. A matching `Cancel`, `POLLHUP`, or `POLLERR` returns an `external build cancelled` error; a different request ID or message kind returns a protocol error; no readable event returns `Ok(())`.

On submission error call `record_submission(OutputSubmissionMetrics::default(), false)` and return a failed completion. A queued cancellation before import must return without invoking the closure.

- [ ] **Step 7: Extend aggregate executor statistics**

Add these serialized fields and increment them under the existing mutex:

```rust
ordinary_requests:       u64,
submitted_requests:      u64,
nar_encode_ns_total:     u64,
nar_bytes:               u64,
add_to_store_ns_total:   u64,
submit_output_ns_total:  u64,
submitted_successes:     u64,
submitted_failures:      u64,
```

Set snapshot `version` to `2` and update existing exact JSON tests. Ordinary requests increment `ordinary_requests`; submitted requests increment `submitted_requests` exactly once even when their import fails.

- [ ] **Step 8: Add server tests for submission, cancellation, and failure**

Construct `ServerState` with a fake `SubmitOutput` closure backed by `Arc<Mutex<Vec<(PathBuf, String, String, PathBuf)>>>`; push cloned `(remote, store_name, output_name, staging_path)` fields from the borrowed request. Add:

```rust
#[test]
fn submitted_native_request_stages_and_submits_exactly_out();
#[test]
fn cancellation_before_import_never_calls_submission();
#[test]
fn submission_failure_reports_failed_completion_without_false_success();
```

The success test asserts one call, output name `out`, physical `.nix-socket`, request derivation name, staging contents, `submitted_successes == 1`, and `ordinary_requests == 0`. The cancellation test asserts the call vector stays empty. The failure test asserts nonzero wait status, diagnostic contains the injected failure, and `submitted_failures == 1`.

- [ ] **Step 9: Run the full focused Rust suite and Clippy**

```bash
cargo test -p nix-ninja builder_rpc --no-default-features
cargo test -p nix-ninja external_builder_server --no-default-features
cargo test -p nix-ninja jit::tests --no-default-features
cargo clippy -p nix-ninja --no-default-features --tests -- -D warnings
```

Expected: measured RPC, URI mapping, submitted staging, concurrency, cancellation, failure, and existing native capture tests all pass.

- [ ] **Step 10: Commit submitted execution and metrics**

```bash
git add crates/nix-ninja/src/builder_rpc.rs \
  crates/nix-ninja/src/jit.rs \
  crates/nix-ninja/src/external_builder_server.rs
git commit -m "feat(exec): submit native CA outputs over builder RPC"
```

### Task 7: Make Real Per-Edge JIT Derivations Opt In Safely

**Files:**
- Modify: `crates/nix-ninja/src/jit.rs:543-590, 1160-1270, 3653-3895`
- Test: `crates/nix-ninja/src/jit.rs`

**Interfaces:**
- Consumes: `NN_EXTB_SUBMIT=1`.
- Produces: a real single-output edge derivation whose features contain both the configured selector and `builder-rpc-v0`, and whose environment omits `out`.
- Rejects: submitted mode without real per-edge socket-v2 execution.

- [ ] **Step 1: Write failing pure feature and derivation-invariant tests**

Extract a pure helper and test it without mutating process-global environment:

```rust
#[test]
fn submitted_edge_features_preserve_selector_and_add_builder_rpc() {
    assert_eq!(
        edge_feature_value(Some("shinobi-edge"), true),
        Some("shinobi-edge builder-rpc-v0".to_owned())
    );
    assert_eq!(edge_feature_value(None, true), Some("builder-rpc-v0".to_owned()));
    assert_eq!(edge_feature_value(Some("shinobi-edge"), false), Some("shinobi-edge".to_owned()));
}

#[test]
fn submitted_real_edge_has_no_out_environment_variable() {
    let mut env = BTreeMap::new();
    configure_single_output_env(&mut env, "edge-1", "hash-output", Some("shinobi-edge"), true);
    assert!(!env.contains_key(&Bytes::from_static(b"out")));
    let features = env.get(&Bytes::from_static(b"requiredSystemFeatures")).unwrap();
    assert!(features.as_ref().split(|byte| *byte == b' ').any(|feature| feature == b"builder-rpc-v0"));
}
```

The ordinary companion calls `configure_single_output_env` with `submitted=false`, then asserts it finds `out` and does not find `builder-rpc-v0`. Existing derivation tests continue to assert exactly one recursive SHA-256 CA output named `out`.

- [ ] **Step 2: Run the JIT tests and verify the new API is absent**

```bash
cargo test -p nix-ninja submitted_edge --no-default-features
```

Expected: compilation fails because feature composition and explicit submitted-mode construction do not exist.

- [ ] **Step 3: Make submission mode explicit in edge construction**

Add:

```rust
fn edge_feature_value(configured: Option<&str>, submitted: bool) -> Option<String> {
    let mut features: Vec<&str> = configured.unwrap_or("").split_whitespace().collect();
    if submitted && !features.contains(&"builder-rpc-v0") {
        features.push("builder-rpc-v0");
    }
    (!features.is_empty()).then(|| features.join(" "))
}

fn external_submit_enabled() -> bool {
    static SUBMIT: std::sync::OnceLock<bool> = std::sync::OnceLock::new();
    *SUBMIT.get_or_init(|| std::env::var("NN_EXTB_SUBMIT").is_ok_and(|value| value == "1"))
}

fn configure_single_output_env(
    env: &mut BTreeMap<Bytes, Bytes>,
    name: &str,
    output_path: &str,
    configured_features: Option<&str>,
    submitted: bool,
) {
    if let Some(features) = edge_feature_value(configured_features, submitted) {
        env.insert(Bytes::from_static(b"requiredSystemFeatures"), Bytes::from(features));
    }
    env.insert(Bytes::from_static(b"name"), Bytes::copy_from_slice(name.as_bytes()));
    if !submitted {
        env.insert(Bytes::from_static(b"out"), Bytes::copy_from_slice(output_path.as_bytes()));
    }
}
```

Change `mk_edge` and `mk_real_edge` to take `submitted: bool`, and make `mk_edge` call `configure_single_output_env` with the cached `JIT_EDGE_FEATURES` value and the standard output hash substitution string.

Pass `false` from mock, chunk, chain, and ready-batch constructors. Pass the session's explicit submission boolean only to real per-edge construction.

- [ ] **Step 4: Reject incompatible session combinations before planning builds**

At resident worker configuration load, enforce:

```rust
if external_submit_enabled() {
    ensure!(real_mode, "NN_EXTB_SUBMIT=1 requires JIT_REAL=1");
    ensure!(!chunk_mode, "NN_EXTB_SUBMIT=1 requires JIT_CHUNK=0");
    ensure!(
        std::env::var("EXTB_TRANSPORT").as_deref() == Ok("socket"),
        "NN_EXTB_SUBMIT=1 requires EXTB_TRANSPORT=socket"
    );
    ensure!(
        std::env::var("EXTB_PROTOCOL").as_deref() == Ok("external-build-v2"),
        "NN_EXTB_SUBMIT=1 requires EXTB_PROTOCOL=external-build-v2"
    );
}
```

Also reject `NN_READY_BATCH` and `NN_CHAIN_COALESCE` when submitted mode is on, because both create multi-output derivations excluded by the MVP.

- [ ] **Step 5: Run all JIT derivation tests and Clippy**

```bash
cargo test -p nix-ninja jit::tests --no-default-features
cargo clippy -p nix-ninja --no-default-features --tests -- -D warnings
```

Expected: ordinary derivations retain their output environment, submitted real edges satisfy Nix's `builder-rpc-v0` invariant, and incompatible modes fail before any store operation.

- [ ] **Step 6: Commit the JIT opt-in**

```bash
git add crates/nix-ninja/src/jit.rs
git commit -m "feat(jit): opt real edges into socket output submission"
```

### Task 8: Wire and Functionally Prove the Three Harness Cells

**Files:**
- Modify: `bench/tramp-vs-coord/harness/_lib.sh`
- Modify: `bench/tramp-vs-coord/harness/chromium-realw.sh:270-310, 410-490`
- Create: `bench/tramp-vs-coord/harness/test-socket-external-builder-v2.sh`
- Create: `bench/tramp-vs-coord/harness/socket-submit-functional.sh`

**Interfaces:**
- Consumes: `EXTB_PROTOCOL=external-build-v1|external-build-v2` and `NN_EXTB_SUBMIT=0|1`.
- Produces: matching Nix config, resident protocol, session banner, aggregate stats, and a real CA identity comparison.

- [ ] **Step 1: Write the failing fast configuration matrix test**

The new test script must call pure helpers from `_lib.sh` in a temporary directory and assert:

```bash
write_socket_external_builder_config "$tmp/v1.conf" x86_64-linux shinobi-edge \
  "$tmp/exec.sock" external-build-v1 0
grep -q '"protocol": "external-build-v1"' "$tmp/v1.conf"

write_socket_external_builder_config "$tmp/v2.conf" x86_64-linux shinobi-edge \
  "$tmp/exec.sock" external-build-v2 0
grep -q '"protocol": "external-build-v2"' "$tmp/v2.conf"

write_socket_external_builder_config "$tmp/submit.conf" x86_64-linux shinobi-edge \
  "$tmp/exec.sock" external-build-v2 1
grep -q '"protocol": "external-build-v2"' "$tmp/submit.conf"

if write_socket_external_builder_config "$tmp/bad.conf" x86_64-linux shinobi-edge \
  "$tmp/exec.sock" external-build-v1 1; then
  echo 'version 1 unexpectedly accepted submitted mode' >&2
  exit 1
fi
```

Also reject unknown protocols and submit values other than `0`/`1`.

- [ ] **Step 2: Run the configuration test and verify the helper is missing**

```bash
bash bench/tramp-vs-coord/harness/test-socket-external-builder-v2.sh
```

Expected: the script fails because `write_socket_external_builder_config` is undefined.

- [ ] **Step 3: Add pure validation/configuration helpers and use them from `chromium-realw.sh`**

Implement `_lib.sh` functions with positional parameters exactly as used above. The writer must emit:

```text
experimental-features = nix-command ca-derivations dynamic-derivations daemon-trust-override external-builders
external-builders = [{"systems":["SYSTEM"],"requiredSystemFeatures":["FEATURE"],"socket":"SOCKET","protocol":"PROTOCOL"}]
```

Omit `requiredSystemFeatures` only when its argument is empty. Return status 2 with a clear diagnostic for invalid combinations.

In `chromium-realw.sh`, default and export:

```bash
EXTB_PROTOCOL=${EXTB_PROTOCOL:-external-build-v1}
NN_EXTB_SUBMIT=${NN_EXTB_SUBMIT:-0}
export EXTB_PROTOCOL NN_EXTB_SUBMIT
```

Extend the session environment-file filter from `NIX_PROTO_|NN_|JIT_` to `NIX_PROTO_|NN_|JIT_|EXTB_`, so the resident JIT worker sees the same protocol combination that generated `nix.conf` and launched `exec-serve`.

Use the helper for socket config. Start the resident service with both variables exported:

```bash
NN_EXEC_SUBMIT_SOCKET="$ESERVER_SOCKET" \
NN_EXEC_STATS_SOCKET="$ESTATS" \
NN_EXEC_PROTOCOL="$EXTB_PROTOCOL" \
  "$NN" exec-serve
```

Export `NIX_PROTO_EXTB_SOCKET_STATS=1` for the three matrix cells and include `EXTB_PROTOCOL`, `NN_EXTB_SUBMIT`, `JIT_CHUNK`, `NN_READY_BATCH`, and `NN_CHAIN_COALESCE` in the session banner.

- [ ] **Step 4: Run the fast configuration test**

```bash
bash bench/tramp-vs-coord/harness/test-socket-external-builder-v2.sh
```

Expected: all valid cells emit the selected protocol and all invalid combinations fail before launching a daemon.

- [ ] **Step 5: Write the real socket-submission functional test**

Reuse only the isolated-store and process-group cleanup functions from `persistent-submit-functional.sh`; do not reuse its generic `build-edge` derivation, because this MVP deliberately requires `jitNativePath`. Launch one explicit `nix-ninja exec-serve` service and configure Nix with `external-build-v2`.

Have the script write a Nix expression whose derivation contains the same native manifest shape as a real JIT edge:

```nix
{ name, content, submit ? false, command ? null }:
let
  bash = builtins.storePath (builtins.getEnv "FUNCTIONAL_BASH");
  selectedCommand = if command == null
    then "printf '%s' '${content}' > result"
    else command;
in derivation {
  inherit name;
  system = "x86_64-linux";
  builder = "${bash}/bin/bash";
  args = [ "-c" ". \"$jitScriptPath\"" ];
  passAsFile = [ "jitScript" "jitNative" ];
  jitScript = "exit 97";
  jitNative = builtins.toJSON {
    version = 1;
    bash = "${bash}/bin/bash";
    command = selectedCommand;
    outputs = [ "result" ];
    deps = [ ];
    materializedDeps = [ ];
    rsp = null;
    nest = null;
    overrides = [ ];
    reloc = null;
  };
  requiredSystemFeatures = [ "shinobi-edge" ]
    ++ (if submit then [ "builder-rpc-v0" ] else [ ]);
  __contentAddressed = true;
  outputHashMode = "nar";
  outputHashAlgo = "sha256";
}
```

The fallback script's exit 97 proves the resident native path executed. Run these cases:

1. ordinary v2 in a fresh store with `submit=false`;
2. submitted v2 in a second fresh store with `submit=true`, the same `name` and `content`;
3. submitted command `exit 23`, followed by a query proving no realisation was published;
4. submitted command using the recorded 30-second sleep, cancel its Nix process group, then build a successful edge on the same service;
5. one `nix build` invocation over two differently named submitted derivations, proving two requests share one handshake.

For the identity assertion, record and compare the absolute CA output paths printed by the ordinary and submitted builds:

```bash
[ "$ordinary_edge_path" = "$submitted_edge_path" ] \
  || die "ordinary and submitted CA identities differ"
```

Assert the relevant executor snapshots report `ordinaryRequests >= 1`, `submittedRequests >= 1`, and `submittedSuccesses >= 1`. The failure phase must increment `submittedFailures`. For case 5, assert the Nix log reports one version-2 handshake and exactly two requests.

- [ ] **Step 6: Run the functional test and diagnose any real protocol mismatch**

```bash
NIX=/home/jaen/Projects/scratchpad/nix-slim-rebase/build/src/nix/nix \
NIX_DAEMON=/home/jaen/Projects/scratchpad/nix-slim-rebase/build/src/nix/nix-daemon \
  bash bench/tramp-vs-coord/harness/socket-submit-functional.sh
```

Expected: all five cases print `PASS`; command failure and cancellation remain request-local; ordinary and submitted output paths are byte-for-byte identical strings.

- [ ] **Step 7: Commit harness configuration and functional coverage**

```bash
git add bench/tramp-vs-coord/harness/_lib.sh \
  bench/tramp-vs-coord/harness/chromium-realw.sh \
  bench/tramp-vs-coord/harness/test-socket-external-builder-v2.sh \
  bench/tramp-vs-coord/harness/socket-submit-functional.sh
git commit -m "test(extb): cover pooled submitted socket builds"
```

### Task 9: Run the EXT4 Cold-Build Matrix and Apply the Gate

**Files:**
- Create: `bench/tramp-vs-coord/harness/socket-external-builder-cold-matrix.sh`
- Modify after measurement: `docs/notes/chromium-real-results.md`

**Interfaces:**
- Consumes: `EXT4_ROOT`, an existing directory whose `findmnt -no FSTYPE --target` result is `ext4`.
- Produces: baseline/reuse/submitted cold and no-op results, executor/Nix statistics, sorted CA-output identity files, and a machine-readable gate summary.

- [ ] **Step 1: Write the matrix script with fail-closed storage and correctness checks**

The script must reject non-EXT4 roots:

```bash
fstype=$(findmnt -no FSTYPE --target "$EXT4_ROOT")
[ "$fstype" = ext4 ] || {
  echo "FATAL: EXT4_ROOT=$EXT4_ROOT is $fstype, expected ext4" >&2
  exit 2
}
```

Define these cones:

```text
libbase  target=libbase.a                                   expected=1280 harvest=base
mojo     target=obj/mojo/public/cpp/base/libmojo_base_lib.a expected=2956 harvest=chrome
```

For each cone run, in order:

1. `external-build-v1`, submit `0`, repetition 1;
2. `external-build-v2`, submit `0`, repetition 1;
3. `external-build-v2`, submit `1`, repetition 1;
4. `external-build-v1`, submit `0`, repetition 2;
5. the fastest correct candidate, repetition 2.

Pass these exact controls into every `chromium-realw.sh start`:

```bash
JIT_CHUNK=0 NN_CHAIN_COALESCE=0 NN_READY_BATCH=0 \
JIT_JOBS=24 JOBS=24 CACHE_LEVERS=1 MEMO=1 WRITEBACK=1 \
EXTB_PROTOCOL="$protocol" NN_EXTB_SUBMIT="$submit"
```

Use a distinct fresh `$EXT4_ROOT/$cone-$protocol-s$submit-r$repeat` for each cell. Run `poke cold`, `poke noop1`, and `poke noop2`, then stop the session.

- [ ] **Step 2: Record exact identities and aggregate timings for every cell**

After the cold poke, write sorted edge output names without `.drv` paths:

```bash
find "$RUN/nix/store" -mindepth 1 -maxdepth 1 -printf '%f\n' \
  | grep -E -- '-edge-[0-9]+$' | sort -u > "$RUN/edge-output-identities.txt"
```

Require the line count to equal the cone's expected count. Compare every candidate file with its same-cone version-1 baseline using `cmp`. Require both no-op replies to contain `"ok":true` and `"built":0`. Copy the before/after executor snapshots, Nix summary, daemon log failure lines, and wall times into one TSV result row.

- [ ] **Step 3: Run the libbase matrix first**

```bash
EXT4_ROOT=/home/jaen/Projects/scratchpad/test-ext4/socket-extb-matrix \
CONE=libbase \
  bash bench/tramp-vs-coord/harness/socket-external-builder-cold-matrix.sh
```

Expected: all identities/counts/no-ops pass. If a correctness check fails, stop without starting Mojo.

- [ ] **Step 4: Run the Mojo matrix only after libbase is correct**

```bash
EXT4_ROOT=/home/jaen/Projects/scratchpad/test-ext4/socket-extb-matrix \
CONE=mojo \
  bash bench/tramp-vs-coord/harness/socket-external-builder-cold-matrix.sh
```

Expected: all 2,956 identities match the ordinary baseline and both no-op passes are clean.

- [ ] **Step 5: Compute the repeat-aware 15% decision**

For each cone, compare the mean of the two version-1 cold walls with the mean of the two fastest-correct-candidate cold walls:

```text
improvement = 100 * (baseline_mean - candidate_mean) / baseline_mean
```

The script exits zero for the full-Chromium gate only when both improvements are at least 15.0%. It must still report connection-only results independently when submitted mode misses the gate.

- [ ] **Step 6: Record the measured outcome and commit only reproducible artifacts**

Append a dated table to `docs/notes/chromium-real-results.md` containing both repetitions, means, identity/no-op status, connection/handshake/request counts, submitted phase totals, and the full-Chromium decision. Do not commit run-store contents or profile captures.

```bash
git add bench/tramp-vs-coord/harness/socket-external-builder-cold-matrix.sh \
  docs/notes/chromium-real-results.md
git commit -m "bench(extb): measure pooled submitted cold builds"
```

- [ ] **Step 7: Run full Chromium only if the recorded gate is green**

When both representative cones clear 15%, run:

```bash
cd /home/jaen/Projects/nix/shinobi/bench/tramp-vs-coord/harness
env NATIVE=0 PROF=1 WRITEBACK=1 \
  R=/home/jaen/Projects/scratchpad/test-ext4/chromium-grid-v2-submit \
  EXTB_PROTOCOL=external-build-v2 NN_EXTB_SUBMIT=1 \
  JIT_CHUNK=0 NN_CHAIN_COALESCE=0 NN_READY_BATCH=0 JOBS=24 \
  ./chromium-grid-chrome.sh
```

If either representative cone misses 15%, do not run this command. Preserve the fastest correct connection-only mode as a separately measured result and use the phase totals to choose the next architecture experiment.

## Final Verification

Run from the Nix repository:

```bash
nix develop -c meson compile -C build nix nix-daemon nix-store-tests
nix develop -c meson test -C build nix-store-tests \
  --test-args='--gtest_filter=ExternalBuilderConfig*:SocketExternalBuilder*' \
  --print-errorlogs
nix develop -c meson test -C build --suite dyn-drv --print-errorlogs
git status --short
```

Run from the Shinobi repository:

```bash
cargo test -p nix-ninja builder_rpc --no-default-features
cargo test -p nix-ninja external_builder_server --no-default-features
cargo test -p nix-ninja jit::tests --no-default-features
cargo clippy -p nix-ninja --no-default-features --tests -- -D warnings
bash bench/tramp-vs-coord/harness/test-socket-external-builder-v2.sh
NIX=/home/jaen/Projects/scratchpad/nix-slim-rebase/build/src/nix/nix \
NIX_DAEMON=/home/jaen/Projects/scratchpad/nix-slim-rebase/build/src/nix/nix-daemon \
  bash bench/tramp-vs-coord/harness/socket-submit-functional.sh
git status --short
```

Expected final state: every focused test passes, both repositories contain only intentional committed changes, version 1 remains functional, version 2 ordinary reuses one control handshake, version 2 submitted produces identical CA identities, and the EXT4 matrix—not intuition—decides whether to start full Chromium.
