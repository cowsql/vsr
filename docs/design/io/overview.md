# I/O layer overview

Covers: `include/vsr-io.h`
Contract: `include/vsr-io.h`
Tests: `tests/integration/engine.c`, `tests/integration/uring_faults.c`, `tests/integration/uring_smoke.c`

## Purpose

The core in `vsr.h` performs no I/O: it consumes events and emits
operations. The I/O layer of [include/vsr-io.h](../../../include/vsr-io.h)
executes those operations on Linux with io_uring. It provides network
transport between replicas, an indexed log store on disk, time, and the
plumbing that lets an application run its own operations. It is a generic
host for the core, not an application.

`VSR_REPLICATED` matters more to it than `VSR_DURABLE`. Where throughput
and latency conflict, the choice is an option the caller sets, not a fixed
policy. The engine applies no defaults: only the zero values the header
names have a meaning of their own (`flush_interval_ns` 0 is 100 ms,
`idle_timeout_ns` 0 is never, `dial_timeout_ns` 0 is
`handshake_timeout_ns`).

This doc holds the layer's architecture: the record boundary, the
caller's loop, engines and threads, and the source layout. The data path and
the modules each have their own doc:

| Doc | Holds |
| --- | --- |
| [data-path.md](data-path.md) | how bytes travel through the layer and who owns them: the ownership model, the receive and send paths, the memory model |
| [engine.md](engine.md) | the engine, the loop entry points and replicas; the pool, the slot table and the deadline set in [engine-tables.md](engine-tables.md) |
| [uring.md](uring.md) | the platform baseline, the io_uring executor and the executor contract |
| [link.md](link.md) | nodes, authorizations, links and the handshake |
| [codec.md](codec.md) | the wire format, the cursor and CRC32C |
| [stream.md](stream.md) | bulk streams |
| [store.md](store.md) | the log store; its format is in [store-format.md](store-format.md), what a start does with the files it finds in [store-open.md](store-open.md), and what it still takes in [store-room.md](store-room.md) |
| [snapshot.md](snapshot.md) | clients files and the joint snapshot ops |
| [../sim.md](../sim.md) | the simulated executor of `vsr-sim.h` |
| [../client.md](../client.md) | the client bookkeeping of `vsr-client.h` |

The core's principles carry over one level down:

| Principle | In this layer |
| --- | --- |
| Single-threaded and event-driven | One engine per thread. No lock on any hot path; threads share nothing |
| Pure planners, like `vsr_step` | The four primitives, and every module they reach, compute over caller memory. They emit work records and consume completion records, and never call the executor |
| Cache-friendly layouts | Contiguous arrays and fixed capacities. Completions are dispatched by table index, not by lookup |
| Zero copy where possible | Received bytes feed the core, the application and forwarded sends in place. Sends from the pool are zero-copy fixed-buffer sends |
| Caller memory, no `malloc` | Layout functions size every region, and the caller supplies it. The pool and the store's tail ring are registered with the executor |
| No callbacks | The application boundary is the core's own vocabulary of ops and events |
| No hidden clock or randomness | The caller passes time to poll and prepare. Init seeds the generator using the executor |

## Invariants

1. **Pure primitives.** `vsr_io_complete`, `vsr_io_poll`, `vsr_io_submit`
   and `vsr_io_prepare` never call the executor. Registration work goes out
   as `FILES_UPDATE` and `PROVIDE` records
   (decisions/pure-engine-primitives). The engine calls the executor only
   in `vsr_io_init`, `vsr_io_deinit`, `vsr_io_attach` and `vsr_io_detach`.
2. **No allocation.** Every region comes from the caller. A layout function
   sizes it with checked arithmetic, and init or attach carves it with the
   same plan. Capacities are fixed by the limits and never grow.
3. **One owner thread.** Only the owner thread calls into an engine. The
   caller handles wakeups outside the engine.
4. **Explicit time and one seed.** The clock reaches the engine
   as the `now_ns` of `vsr_io_poll` and `vsr_io_prepare`, and the engine's
   time never goes back (`vsr_io_engine_advance`). The engine seeds its
   generator once at init from the executor's `random`
   (decisions/engine-entropy).
5. **Tagged records.** Every record the engine submits carries
   `vsr_io_options.owner` in the top byte of `user_data`. A completion
   with another tag, a slot index beyond the table, a kind or generation
   that does not match its slot, or a free slot is dropped and counted in
   the slot table; `vsr_io_stats` has no counter for it.
6. **Split leases.** A caller lease has `VSR_IO_LEASE_ENGINE` clear; an
   engine lease has it set and never reaches the caller. A RELEASE op goes
   to the owner its bit names.
7. **A frame fits one slab.** `slab_bytes` holds the largest frame of every
   attached replica; attach refuses a replica whose frame would not fit
   (decisions/frame-fits-one-slab).
8. **Counted slabs.** A slab is FREE, KERNEL or HELD. It becomes FREE only
   when its references are zero and the kernel has left it. It goes back
   to the ring only above the provision floor: the part of the reserve
   internal users do not hold, the caller's untaken share and the part of
   the leases' share no lease holds (decisions/pool-shares,
   decisions/lease-slabs).
9. **One driver-independent engine.** The engine uses the executor's
   setup and teardown callbacks, but sees only records during the loop.
   The same engine runs over a real ring and the simulation.

## How it works

### Layers

```
              ┌────────────────────────────────────────────────────────┐
              │ application core: sans-IO state machine                │
              │ (no I/O, no clock, no allocation; memory from caller)  │
              └──────────▲───────────────────┬───────────────────┬─────┘
   forwarded ops:        │                   │ caller events:    │ the caller's
   APPLY, READ_READY,    │                   │ COMPLETE, REQUEST │ own records
   SNAPSHOT_*, REPLY,    │                   │ CLIENT_QUERY,     │ (its owner
   RELEASE(caller lease) │                   │ READ, CHECKPOINT, │  tag)
   + rails: HANDSHAKE,   │                   │ STOP, STREAM_*    │
   STREAM_*, STATUS,     │                   │                   │
   LINK_WANTED           │                   │                   │
┌────────────────────────┴───────────────────▼─────────────────┐ │
│ engine: struct vsr_io (one per thread)                       │ │
│                                                              │ │
│  replica[g] ──┐    links          store        deadlines pool│ │
│   vsr core    │    codec + link   log layout    set     slabs│ │
│   (vsr.h)     │    state machine  + indexes                  │ │
│               │                                              │ │
│  executes: SEND, LOAD, STORE, SYNC, RECLAIM,                 │ │
│            RELEASE(engine leases); forwards the rest upward  │ │
└──────────────┬───────────────────────────────▲───────────────┘ │
   submission  │ batch                         │ completion       │
   records     ▼                               │ records          ▼
┌──────────────────────────────────────────────┴─────────────────────────┐
│ executor: vsr_io_executor_ops (submit_and_wait / reap / now / random)  │
├────────────────────────────────────┬───────────────────────────────────┤
│ vsr_io_uring_*                     │ vsr_sim_*                         │
│ record -> SQE, CQE -> record       │ virtual disks, network, clock,    │
│ real clock, real ring              │ faults; one world, an executor    │
│                                    │ per node                          │
└────────────────────────────────────┴───────────────────────────────────┘
```

The engine executes the core ops it can: SEND, LOAD, STORE, SYNC, RECLAIM
and RELEASE of its own leases. SNAPSHOT_CAPTURE, SNAPSHOT_FETCH,
SNAPSHOT_SYNC and SNAPSHOT_DROP are joint: the engine does its half and
forwards the op for the caller's (decisions/joint-snapshot-ops). It forwards
APPLY, READ_READY, REPLY, SNAPSHOT_INSTALL and RELEASE of caller leases
verbatim (decisions/no-application-callbacks), but for the first INSTALL of a
recovery, which it issues itself
(decisions/image-installed-before-the-row). It adds its own rails:
HANDSHAKE, the STREAM_* ops, STATUS and LINK_WANTED.

### The record boundary

The engine emits submission records (`struct vsr_io_sqe`, 64 bytes) and
consumes completion records (`struct vsr_io_cqe`, 16 bytes). Each describes
one operation or reports its result (decisions/executor-is-the-seam).
Where a flag is named after an io_uring flag, its semantics are io_uring's.

The caller can execute records through the batch interface
`struct vsr_io_executor_ops` (decisions/runtime-executor-indirection).
The Linux executor (`vsr_io_uring_*`) and the [simulation](../sim.md)
implement the same [contract](uring.md). With its own ring, the caller
can use the translation kit instead. The engine only needs the executor's
registration and entropy callbacks, not its loop operations.

### A loop-less library

The caller drives the engine through `vsr_io_complete`, `vsr_io_poll`,
`vsr_io_submit` and `vsr_io_prepare`. It owns the loop, reads the clock and
chooses when to submit or wait. One iteration:

```text
 now = caller's monotonic clock
 reap completions
 for each completion:
     route by owner tag to vsr_io_complete or the caller's own handler

 do {
     vsr_io_poll(io, now, ops, capacity, &n, &flags)
     handle the forwarded ops and collect new events
     offer events with vsr_io_submit; account for the accepted prefix
 } while (n > 0 || events were taken || (flags & VSR_IO_POLL_MORE))

 ensure the driver can accept a whole engine batch
 vsr_io_prepare(io, now, records, capacity, &count, &deadline)
 submit the engine's batch and any of the caller's work
 wait as appropriate, no later than min(deadline, the caller's deadline)
```

`vsr_io_complete` steps no core. It dispatches each completion to the
module that owns its slot kind: links, store, snapshots, streams or the
engine's file slots. That module updates its state and queues what the
core must see, such as a MESSAGE from a receive or a SEND's completion
once the kernel no longer reads its bytes. Poll steps each replica's core
with its queued inputs and TIME, routes the engine's ops and returns the
forwarded ops. The caller handles events refused at submit and keeps any
it wants to offer again.

Prepare turns module queues into records. Sends are coalesced per link and
STOREs packed into writes, with a flush if a SYNC is pending. Receives and
accepts are rearmed; one `PROVIDE` at the end of the batch lists recycled
slabs. Provision happens before the batch can run, so a receive armed in
that batch sees the slabs. The engine arms no timer record. It returns the
earliest deadline, or `now` when the batch fills or a stream only needs
another poll. The caller uses the deadline to decide when to drive the
engine again. Poll steps and prepare only flushes, so the iteration is the
batching unit; the caller sets any completion batching policy.

On an application-owned ring, the caller reserves space for the whole
engine batch, translates it in order with `vsr_io_ring_prep` and publishes it
together. It translates completions with `vsr_io_ring_cqe`. Ring submission
and wait errors are the caller's to handle, not engine status. See the
[ring contract](uring.md) and [the kv example](../../../examples/README.md).

### Engines and threads

Each engine runs on one thread. A group lives on exactly one engine.
Scaling out is N engines on N cores that share nothing.
The application can send work between engines through its own queue and
wake the destination's loop itself, for example through its driver
(decisions/cross-engine-wakeup). Each engine holds its own links to each
peer node, so two engines in one process hold two connections to the same
peer.

```
 process
 ┌───────── thread 0 ─────────────┐   ┌───────── thread 1 ─────────────┐
 │ engine 0, caller's loop        │   │ engine 1, caller's loop        │
 │ groups {A, C, E}               │   │ groups {B, D}                  │
 │ own links to nodes 2 and 3     │   │ own links to nodes 2 and 3     │
 └──────────────▲─────────┬───────┘   └───────▲─────────┬──────────────┘
                │         └── application wake ┘         │
                └────────── + application queue ────────┘
 a group lives on exactly one engine; engines share nothing
```

### Multi-group shape

The same nodes may run several independent groups, each with its own log
(decisions/multi-group-api-shape):

- one `struct vsr_io_replica` per group on an engine, and at most one per
  cluster (`vsr_io_attach` refuses a second with `EINVAL`);
- links keyed by node and shared by the engine's groups; a MESSAGE goes to
  the replica of the envelope's cluster;
- one store directory per group;
- a node identity apart from the per-cluster replica IDs.
  `vsr_io_authorize` maps a cluster and replica pair to a node.

Nothing is tuned for many groups: there is no cross-group batching beyond
the per-link send coalescing, and no shared store.

### Source layout and dependency order

```
 src/io/             the engine, its planners and the io_uring executor
   cursor.h          cursor.c     boundary-aware byte reader
   crc32c.h          crc32c.c     CRC32C
   wire.h                         byte layouts (network, store, clients file)
   codec.h           codec.c      host structs <-> wire; region sizing
   pool.h            pool.c       slabs, references, provided-ring bookkeeping
   slots.h           slots.c      the user_data table
   deadline.h        deadline.c   the deadline set
   link.h            link.c       nodes, authorizations, links, handshake,
                                  send coalescing, receive framing
   stream.h          stream.c     bulk streams, both roles
   store.h           store.c      log format, indexes, tail ring, writes,
                                  recovery
   snapshot.h        snapshot.c   clients files and the joint snapshot ops
   engine.h          engine.c     struct vsr_io: layout, init, close, the
                                  helpers every module calls
                     replica.c    replica layout, attach, detach, status
                     loop.c       the primitives and op routing
   uring.h           uring.c      vsr_io_uring_* over the io_uring syscalls
   uapi/io_uring.h                the kernel's UAPI headers, vendored
   uapi/io_uring/zcrx.h           (uapi/README.md)
 src/sim/            the simulated world: sim.h, world.c net.c disk.c exec.c
 src/client/         the client bookkeeping: client.c
```

The private headers are layered, lowest first:

| Level | Headers | Include |
| --- | --- | --- |
| 0 | `crc32c.h`, `cursor.h` | nothing |
| 0 | `wire.h`, `pool.h`, `slots.h` | `vsr-io.h` |
| 0 | `deadline.h` | `vsr.h` |
| 1 | `codec.h` | `cursor.h`, `wire.h` |
| 2 | `link.h`, `store.h` | `codec.h` |
| 2 | `stream.h` | `cursor.h` |
| 3 | `snapshot.h` | `store.h` |
| 4 | `engine.h` | every header above but `crc32c.h`, which only `.c` files include |
| - | `uring.h` | `vsr-io.h`, `uapi/io_uring.h` |
| - | `sim/sim.h` | `vsr-sim.h` |

The planners' implementation files (`link.c`, `stream.c`, `store.c`,
`snapshot.c`) include `engine.h` and take `struct vsr_io *` to reach the
engine-wide tables, as the core's modules take `struct vsr *`. Through it
they call one another: the link module hands stream frames to the stream
module, and the snapshot module moves clients files over streams. Apart
from the executor itself, only `engine.c` and `replica.c` call into the
executor (invariant 1). `client.c` uses
`crc32c.h` and nothing else of the I/O layer.

Two parts touch the kernel or the heap. `uring.c` calls the
`io_uring_setup`, `io_uring_enter` and `io_uring_register` syscalls,
`mmap` and `munmap`, `clock_gettime`, `getrandom`, `eventfd` with its
`read` and `write`, and `close`. The simulation
allocates with `malloc`. Every other I/O module is a planner over records.
All of it is one archive, `src/libvsr.a` (decisions/one-library-archive).

## Edges

- **The core** (`vsr.h`). The engine drives each replica's core through
  `vsr_step_many` and executes or forwards every op it emits. Its rules on
  leases, pins and completions hold unchanged; see
  [../core/overview.md](../core/overview.md).
- **The application.** It sees forwarded ops and submits events in the
  core's vocabulary (decisions/no-application-callbacks). It owns its
  client protocol (decisions/no-client-facing-surface), its own files
  (decisions/application-owns-its-files) and, through `vsr_io_adopt` and
  the EXTERNAL handshake, any authentication beyond TRUSTED.
- **The executors.** [uring.md](uring.md) and [../sim.md](../sim.md)
  implement the seam; [uring.md](uring.md) holds the contract.
- **The modules.** [engine.md](engine.md) holds the loop entry points in
  detail: the step loop, op routing and replica life cycle;
  [engine-tables.md](engine-tables.md) the pool, slots and deadlines. The
  table under "Purpose" names the others.
- **The client** ([../client.md](../client.md)) shares CRC32C with this
  layer and nothing else.

## Failure handling

- **Return codes.** The public calls return `VSR_OK`; `VSR_EINVAL` for a
  malformed input the caller must fix, or a call the engine's state
  refuses (attach, adopt or a slab acquire on a closing engine);
  `VSR_ELIMIT` for a capacity that can never be met or a full table;
  `VSR_AGAIN` for a full queue; `VSR_EBUSY` for close, deinit and detach
  called too early and for attach with every replica entry taken; or an
  `enum vsr_io_status` where the result is an op's completion. A negative errno appears in completion records,
  in the executor's return values, in the public calls that pass an
  executor's errno through (`vsr_io_init`, `vsr_io_attach`,
  `vsr_io_deinit`), and in `vsr_io_stats.failure`,
  `vsr_io_node_status.last_error` and `vsr_io_store_status.error`.
- **Fatal engine errors** set `vsr_io_stats.failure`: a failed PROVIDE, or a
  programming errno (decisions/errno-classes) from listener setup, ACCEPT
  or a slot clear. The caller checks this status. A listener or slot
  clear that meets a shortage or an environment errno retries after
  `vsr_io_engine_backoff`, and an environment errno is shown in
  `vsr_io_stats.waiting`. The caller handles its driver's submission and
  wait errors separately.
- **Foreign or stale completions** are dropped (invariant 5).
- **Lost links** close. Their messages already on the wire complete
  RETRY; the others wait while the node is redialed, and complete RETRY
  once it is unlinked (see [data-path.md](data-path.md) "Send path").
- **Malformed ops.** A STORE, SYNC, RECLAIM or LOAD the store refuses, or
  a LOAD without its read, completes FAILED.
- **A disk that is full or fails for now** makes the store wait and try
  again, in both durability modes; the STATUS op says so. An error that no
  wait ends fences the replica ([store.md](store.md) "Failed operations
  of a running store").
- **Refused events.** `vsr_io_submit` leaves a refused event unconsumed
  with its code for the caller to handle. An event the core itself refuses
  with `EINVAL` at a step is dropped and counted: a caller lease goes back
  through a RELEASE op, a MESSAGE's engine lease is freed.

## Tests

- `tests/integration/engine.c` runs real engines, cores and stores on
  simulated nodes through the loop of `vsr-io.h` (`tests/lib/io_world`),
  with the purity guard (`tests/lib/pure_executor.h`) armed around every
  primitive (invariant 1). Each application checks its state against the
  cluster's history at every APPLY and INSTALL.
- `tests/integration/uring_faults.c` runs a replicated group over real
  rings, three engines on their own io_uring linked over `AF_UNIX`, with
  the same guard and seeded faults (invariants 1 and 9).
- `tests/integration/uring_smoke.c` exercises every opcode and flag of the
  seam against the kernel through the public `vsr_io_uring_*` API.
- `tests/integration/executor_conformance.c` runs one contract suite over
  both executors ([uring.md](uring.md)).
- `tests/unit/slots.c` pins the user_data layout (invariant 5);
  `tests/unit/pool.c` the slab states and shares (invariant 8);
  `tests/unit/engine_tables.c` the engine's layout and capacities
  (invariant 2). [engine.md](engine.md) lists the engine's unit tests.

## Known limits

- Deferred additions behind existing seams (decisions/deferred-features):
  `MSG_RING` for cross-engine completions (open/uring-msg-ring),
  zero-copy receive (open/uring-zero-copy-receive), a store-only IOPOLL
  executor (open/uring-store-iopoll), the KEYED handshake
  (open/link-keyed-handshake), block devices (open/store-block-devices),
  and a public atomic-publish helper (open/engine-atomic-publish-helper).
- The simulation answers some operations differently from Linux within
  the contract (open/sim-kernel-divergence).
- `vsr_io_options.cache_line_bytes` is checked but has no effect on the
  engine's layout (open/engine-cache-line-unused).
