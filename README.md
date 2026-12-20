# VSR

VSR is a C11 library for Viewstamped Replication: one ordered history of
commands, replicated across a group that can recover from crashes and change
membership.

The core is deterministic, single-threaded, and asynchronous. An application
supplies events and receives operations to execute. The core performs no I/O,
reads no clocks, invokes no callbacks, and allocates no memory. Transport,
storage, application execution, and scheduling belong to the host.

One static library, `libvsr.a`, holds four parts, each with its own public
header:

| Header | Part |
| --- | --- |
| [include/vsr.h](include/vsr.h) | The replication core. |
| [include/vsr-io.h](include/vsr-io.h) | A host for the core on Linux io_uring: network links between nodes, an on-disk log store, timers, and bulk streams. |
| [include/vsr-sim.h](include/vsr-sim.h) | A deterministic simulated world that runs the io_uring host's code without a kernel, for tests. |
| [include/vsr-client.h](include/vsr-client.h) | The bookkeeping of a client of a group, with no I/O. |

The application runs its own commands in every case: the io_uring host
executes network and storage work and forwards the rest to the caller.

## Execution model

```text
requests · reads · peer messages · time · completions
                     │
                     ▼
                 vsr_step_many
                     │
                     ▼
sends · replies · storage · application · snapshots · buffer releases
                     │
                     └──────── host executes and reports completions
```

One owner drives each instance. Network, storage, and snapshot work can run
concurrently outside it; completions return to the owner as events. Batches
amortize dispatch and persistence. Scatter/gather payloads and explicit buffer
leases allow shared immutable data without requiring copies. A caller-provided
arena bounds core memory independently of stored log and client history.

The API covers replication, view changes, recovery, membership handoff,
nonvoting warm-up, witnesses, duplicate suppression, checkpoints, and state
transfer. Reads can be logged commands, linearizable quorum barriers, or local
reads constrained by an applied-operation minimum.

## Integration

Include [include/vsr.h](include/vsr.h). It needs only C11 and the standard
`<stddef.h>` and `<stdint.h>`; its structures are logical host objects, not wire
or disk formats.

1. Define the cluster and replica identities, the seed membership, the start
   mode (`VSR_START_NEW`, `VSR_START_RECOVER` or `VSR_START_JOIN`), the
   durability policy, timeouts, and resource limits in `struct vsr_options`.
2. Call `vsr_layout`, provide the requested aligned arena, and call `vsr_init`.
3. Feed requests, reads, messages, monotonic time, and operation completions
   through `vsr_step` or `vsr_step_many`.
4. Dispatch every returned operation. Retry only unconsumed input; drain ready
   work when instructed and arm the returned deadline.
5. Submit a `VSR_EVENT_STOP` event, finish or cancel issued operations, process
   every buffer release, and call `vsr_deinit` once the instance reaches
   `VSR_STATE_STOPPED` with no outstanding operations or leases; before that it
   returns `VSR_EBUSY`.

An input payload stays immutable until the core returns its lease in a
`RELEASE` operation, and an operation's data stays immutable until its
completion is accepted. Every operation except `RELEASE` requires one
completion, including failed submissions and cancellations. A send completion
releases buffers; a peer acknowledgment advances replication.

A group with `n` members and failure threshold `f` requires `n >= 2f + 1` and uses
quorums of `n - f`. At least `f + 1` members are full replicas, which execute
application commands; witnesses vote and store protocol state and log entries,
but never lead or execute. Every replica uses the same durability policy.
`VSR_DURABLE` persists safety state before dependent protocol actions.
`VSR_REPLICATED` relies on surviving replicas: a member recovers from a quorum
after every restart.

Reconfiguration ends an epoch at a committed log entry and transfers that history
to the next group. A successful `CHECK_EPOCH` for the target epoch certifies that
the handoff into it is complete, so the old donors can retire. Client retries
retain their original request identity and body across redirects. Full replicas
preserve duplicate suppression in indexed storage and checkpoints, independently
of the in-memory cache.

### The io_uring host

[examples/](examples/README.md) has a whole application on it, a replicated
key-value service.

[include/vsr-io.h](include/vsr-io.h) plans I/O for Linux 6.18 or later.
The application owns the ring; `vsr_io_ring_prep` and `vsr_io_ring_cqe`
translate between vsr records and the ring's entries. The translation kit
borrows the ring and registers buffers through its ordinary descriptor. It
neither uses liburing nor probes the kernel. The same records run in the
simulation of [include/vsr-sim.h](include/vsr-sim.h).

An engine (`struct vsr_io`) hosts one or more replicas, each a core bound to
one store directory, which must exist. The engine handles `SEND`, `LOAD`,
`STORE`, `SYNC`, `RECLAIM`, and the release of its own network buffers
without forwarding those ops; it emits records for the I/O it needs.
It forwards `APPLY`, `READ_READY`, the snapshot operations, `REPLY`, and the
release of caller leases to the caller, which completes them with events.
Time and peer messages are the engine's; the caller submits requests, client
queries, reads, checkpoint hints, completions, and `STOP`.

1. Set up the ring and its sparse file and buffer tables, then initialize
   the kit (`vsr_io_ring_layout`, `vsr_io_ring_init`) and the engine
   (`vsr_io_layout`, `vsr_io_init`). Set `options.registrar` to
   `vsr_io_ring_registrar(kit)` for buffer registration and fill
   `options.seed` (four `uint64_t` words) with fresh entropy wherever
   generated IDs and nonces must not repeat. Fixed seeds support deterministic tests. The caller
   supplies the memory for the kit and the engine.
2. Name the peer nodes with `vsr_io_node_set`, and say which node may act as
   which replica of which cluster with `vsr_io_authorize`.
3. Attach each replica with `vsr_io_replica_layout` and `vsr_io_attach`,
   passing its core options, its store options, and its store path.
4. Drive the engine from your loop on one thread. Reap and route the
   engine's translated completions to `vsr_io_complete`. Use `vsr_io_poll`
   and `vsr_io_submit` to exchange operations and events. Reserve ring
   space for the whole batch before calling `vsr_io_prepare` for records
   and the next deadline. Translate the batch and publish it together,
   without interleaving other entries. Your loop handles submission,
   waiting, errors and wakeups. After a short submission at a chain boundary,
   leave the unconsumed SQ entries in place for the next enter; never submit
   a severed linked suffix as it stands. A ring using `DEFER_TASKRUN` does not
   reliably wake epoll or another ring polling it; omit that flag if waiting
   elsewhere.
5. To stop, submit `STOP` to each replica. After the `STATUS` operation that
   reports `VSR_STATE_STOPPED`, call `vsr_io_detach`, which returns
   `VSR_EBUSY` until the store's own writes finish, then `vsr_deinit` on
   `vsr_io_replica_core`. Then `vsr_io_close`, keep driving until
   `vsr_io_get_stats` reports the engine closed, and call `vsr_io_deinit`.
   Complete, or cancel and reap, any other I/O that can still touch memory
   before freeing it. Closing the ring is not a drain.

A `STORE` completes once its record is packed and readable, not yet
durable; only `SYNC` waits for the write and a flush. Under `VSR_REPLICATED` the log is written behind and
flushed on an interval. Links authenticate in one of two modes. `TRUSTED`
takes a peer's node identity on its word and checks integrity by CRC32C
only, for a private network or one secured underneath. `EXTERNAL` hands each
new connection to the caller to run its own handshake, such as TLS. Bulk
streams carry snapshot and other bulk transfers on their own connections, so they never
delay protocol messages.

[include/vsr-sim.h](include/vsr-sim.h) is test infrastructure. It provides
one world with a virtual clock, network, and disk per node, and seeded faults.
The engine and application logic that uses the shared records run unchanged
with a simulation driver. `vsr_sim_registrar` supplies registration for the
current node incarnation. The same seeds and harness calls replay a run
exactly. Unlike the other parts, the world allocates on the heap.

[include/vsr-client.h](include/vsr-client.h) keeps a client's side of the
protocol without I/O. A lane is one client incarnation with one request in
flight. The client retries an uncertain outcome with the same request,
follows redirects to the primary and to a new epoch, backs off on `BUSY`, and
supplies the minimum operation for causal reads. The cluster keeps one record
forever for every incarnation, so open lanes once per client process, not
per request. `vsr_client_export` and `vsr_client_import` carry a client's
lanes across its restarts.

## Documentation and checks

- [Model](docs/design/model.md): the failure model, guarantees, and performance
  constraints.
- [Public header](include/vsr.h): types, lifetimes, limits, and function contracts.
- [Protocol contract](docs/protocol.md): quorums, message validation, recovery,
  reads, and membership transitions.
- [Adapter reference](docs/vsr-api.md): driving, storage, snapshots, and failures.
- [I/O layer design](docs/design/io/overview.md): the io_uring host, its
  record seam, store, streams, and client model; the decisions behind them
  are in [docs/design/decisions/](docs/design/decisions/).
- [Internal design](docs/design/README.md): the design tree for those who
  change the code, including test layers, campaigns, and coverage of the
  validation matrix.

Build from Git and run the tests with Clang, ASan and UBSan:

```sh
./bootstrap
mkdir -p build/asan
cd build/asan
../../configure --enable-werror
make -j"$(nproc)" check
```

The build produces `src/libvsr.a`. `make check` builds a compile-only check of
the headers and runs the unit, integration, regression, fuzzy and walkthrough
test layers:

- unit tests of the library's modules and the test harnesses;
- integration tests: public protocol and adapter contract scenarios, an
  independent conformance suite for the driver-facing API, and the io_uring
  host end to end over the simulation and over real rings, which are skipped
  without a usable io_uring;
- regression reproducers of bugs (`tests/regression`); the ones listed in
  `XFAIL_TESTS` in `Makefile.am` reproduce open bugs and are expected to fail;
- six deterministic seeded fault simulations of a whole group: five of the core
  (`tests/fuzzy/cluster`, `tests/fuzzy/cluster_extended`,
  `tests/fuzzy/cluster_late_votes`, `tests/fuzzy/cluster_late_membership` and
  `tests/fuzzy/cluster_room`) and one of the io_uring host
  (`tests/fuzzy/iocluster`);
- six runnable [walkthroughs](tests/walkthroughs/README.md), each a narrated
  program that shows one feature of the core in memory, over a small key-value
  store application.

The seeded scheduler checks agreement, storage prerequisites, buffer
immutability, read fences, and eventual progress after faults stop. Seeds,
profiles, and optional action traces make failures replayable; a campaign mode
runs many seeds in one process and prints the replay command of each failure.
The libFuzzer harnesses and the benchmark run only on request. `make examples/kv`
builds the [key-value service](examples/README.md), which neither `make` nor
`make check` does. A [Jepsen test](tests/jepsen/README.md) runs three of its
servers as real processes, on a network of their own, and checks that what its
clients see is strictly serializable.

For an uninstrumented installation, configure a separate build with
`CFLAGS='-O2 -g' ../../configure --disable-sanitize --prefix=/your/prefix`, then
run `make check` and `make install`. The installation includes the four public
headers, `libvsr.a`, and a `vsr.pc` file for `pkg-config`. Sanitizers default
to enabled for development; use the uninstrumented build when linking ordinary
consumers.

Arena size depends on the explicit capacity limits, independently of stored
history and payload backing allocations. Batching, output capacity, durability,
cache sizes, and checkpoint policy remain caller choices.
`make benchmark` measures arena use and the time spent in `vsr_step` alone,
apart from the in-memory test host's own costs; see
[benchmark notes](tests/benchmark/README.md).

See [development](docs/development.md) for dependencies, compiler options,
formatting, static analysis, Valgrind, coverage, fuzzing, distribution checks,
and what CI runs.
The [test layout](tests/README.md) has unit, integration, fuzzing and fault
simulation, regression, benchmark and Jepsen layers.
