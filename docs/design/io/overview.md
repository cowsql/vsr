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
`wait_min_complete` 0 is 1, `idle_timeout_ns` 0 is never).

This doc holds the layer's architecture: the executor seam in outline,
the loop, engines and threads, the ownership and memory models, and the
source layout. The modules each have their own doc:

| Doc | Holds |
| --- | --- |
| [engine.md](engine.md) | the engine, the loop entry points, replicas, the pool, the slot table and the deadline set |
| [uring.md](uring.md) | the platform baseline, the io_uring executor and the executor contract |
| [link.md](link.md) | nodes, authorizations, links and the handshake |
| [codec.md](codec.md) | the wire format, the cursor and CRC32C |
| [stream.md](stream.md) | bulk streams |
| [store.md](store.md) | the log store; its format is in [store-format.md](store-format.md) |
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
| No hidden clock or randomness | Time and entropy come from the executor, so a simulation supplies both |

## Invariants

1. **Pure primitives.** `vsr_io_complete`, `vsr_io_poll`, `vsr_io_submit`
   and `vsr_io_prepare` never call the executor. Registration work goes out
   as `FILES_UPDATE` and `PROVIDE` records
   (decisions/pure-engine-primitives). The executor is called only by
   `vsr_io_init`, `vsr_io_deinit`, `vsr_io_attach`, `vsr_io_detach`,
   `vsr_io_wake` and the loop (`vsr_io_run` or the caller's own).
2. **No allocation.** Every region comes from the caller. A layout function
   sizes it with checked arithmetic, and init or attach carves it with the
   same plan. Capacities are fixed by the limits and never grow.
3. **One owner thread.** Only the owner thread calls into an engine.
   `vsr_io_wake` is the one exception: it sets an atomic flag and calls the
   executor's `wake`.
4. **The executor's clock and entropy only.** The clock reaches the engine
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
9. **One executor-blind engine.** The engine reaches the kernel only
   through `struct vsr_io_executor`, so library code is byte-identical over
   the io_uring executor and the simulation.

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
verbatim (decisions/no-application-callbacks). It adds its own rails:
HANDSHAKE, the STREAM_* ops, STATUS and LINK_WANTED.

### The executor seam

The seam between deterministic code and the kernel is the executor, a
virtual io_uring (decisions/executor-is-the-seam):

- a submission record, `struct vsr_io_sqe` (64 bytes), describes one
  kernel operation;
- a completion record, `struct vsr_io_cqe` (16 bytes), reports its result;
- `struct vsr_io_executor_ops` submits a batch and waits, reaps a batch,
  reads the clock, draws entropy, registers files, buffer regions and
  buffer rings, provides buffers and wakes the loop.

The operation set is the subset the library needs. Where a flag is named
after an io_uring flag, its semantics are io_uring's. Two executors
implement it: `vsr_io_uring_*` over a real ring ([uring.md](uring.md)) and
the simulation of `vsr-sim.h` ([../sim.md](../sim.md)). [uring.md](uring.md)
holds the contract both satisfy.

The seam is an interface at run time, not a compile-time switch
(decisions/runtime-executor-indirection). It is shaped by batch: the loop
makes one indirect call to submit and one to reap per iteration, and every
per-record path is direct inside the executor.

### A loop-less library

The library owns no loop. Its primitives are `vsr_io_complete`,
`vsr_io_poll`, `vsr_io_submit` and `vsr_io_prepare`, and `vsr_io_run` is a
ready-made loop built from them (decisions/ready-made-loop). One iteration:

```
 loop {
   ── 1. reap ───────────────────────────────────────────────────────────
   now = ex->now(ctx)
   n = ex->reap(ctx, cqes, batch)
   for each cqe:
       VSR_IO_OWNER(cqe.user_data) == options.owner
           ? vsr_io_complete(io, &cqe, 1)   // dispatch by slot kind
           : the caller's own handling

   ── 2. run until quiescent ────────────────────────────────────────────
   do {
       vsr_io_poll(io, now, ops, cap, &k, &flags)
           // steps every core with its queued events plus TIME(now)
           // through vsr_step_many; ops the engine executes go to the
           // link, store and snapshot modules; forwarded ops come back
       m = caller's step(ops, k, events)
       vsr_io_submit(io, events, m, &consumed)  // queued for the next poll
   } while (k > 0 || events were taken || (flags & VSR_IO_POLL_MORE))

   ── 3. prepare ────────────────────────────────────────────────────────
   vsr_io_prepare(io, now, batch, cap, &count, &deadline)
           // turns module queues into records: sends coalesced per link,
           // STOREs packed into one write (+ one flush if a SYNC is
           // pending), receives and accepts re-armed, descriptors
           // installed (FILES_UPDATE), freed slabs provided (one PROVIDE
           // record); returns the earliest engine deadline, or now
           // when the records filled the batch
   the caller appends its records; deadline = min(deadline, the caller's)

   ── 4. block once ─────────────────────────────────────────────────────
   ex->submit_and_wait(ctx, batch, count, want, wait_min_ns, deadline)
 }
```

`vsr_io_complete` steps no core. It hands each completion to the module
that owns its slot kind: links, store, snapshots, streams or the engine's
file slots. That module updates its state and queues what the core must
see, such as a MESSAGE from a receive or a SEND's completion once the
kernel no longer reads its bytes.

The engine arms no timer record. Every engine deadline (the cores', dial
backoff, handshake and idle timeouts, flush interval, sync delay, stream
inactivity, clients-file step retries and deferred completions) comes back
as the `deadline_ns` of `vsr_io_prepare`, which the loop passes to
`submit_and_wait`. When prepare fills the batch, records stay queued and
the deadline is the engine's current time, so the loop comes straight
back. Prepare keeps one place for the PROVIDE record and writes it after
its other records; the executor runs it before every other record of the
batch, so a receive armed in the same batch sees the slabs.

Poll steps, and prepare only flushes, because the iteration is the
batching unit. Everything packed, coalesced or armed in one iteration
reaches the kernel in one submission, unless it overfills the batch.
`want` and `wait_min_ns` trade
latency for batching on the completion side: a longer wait lets more STOREs
share one write and more messages share one send. The clock is read once
per iteration and passed to both the caller and the engine, so simulated
time reaches the core by the same path as real time.

`vsr_io_run` is that iteration with `struct vsr_io_hooks`:

- `want` is `wait_min_complete`, or 1 when it is zero; `min_wait_ns` is
  `wait_min_ns`.
- The batch is `limits.batch` records. The `prepare` hook is called only
  when the engine left room, and what it reports beyond the room is cut.
- An event the engine refuses with any code but `AGAIN` (`EINVAL`,
  `ELIMIT`) is dropped and counted internally; `vsr_io_stats` has no
  counter for it. `AGAIN` keeps it and the events after it for the next
  round. While events wait, the deadline is `now`, so the wait does not
  block.
- It returns `VSR_OK` once the engine is closed, no replica is attached and
  nothing is left to submit; `vsr_io_stats.failure` once that is set; or
  the executor's negative errno from `submit_and_wait`.

### Three loop forms

| Form | Who owns the loop | Mechanism |
| --- | --- | --- |
| Ready-made | The library | `vsr_io_run` with `struct vsr_io_hooks`: complete, step and prepare. They are the only callbacks in the header |
| Caller-owned | The caller | The four primitives over the engine's executor. The caller adds its own records to the same batch and dispatches completions by owner tag: the shared-ring case |
| Pre-existing ring | The caller | The caller implements `vsr_io_executor_ops` over its own ring; the engine cannot tell |

### Engines and threads

Each engine runs on one thread with its own executor. A group lives on
exactly one engine. Scaling out is N engines on N cores that share nothing.
Traffic between engines is an executor wake (`vsr_io_wake`) plus a queue
the application keeps, never a lock on the hot path
(decisions/cross-engine-wakeup). Each engine holds its own links to each
peer node, so two engines in one process hold two connections to the same
peer.

```
 process
 ┌───────── thread 0 ─────────────┐   ┌───────── thread 1 ─────────────┐
 │ engine 0 on executor 0         │   │ engine 1 on executor 1         │
 │ groups {A, C, E}               │   │ groups {B, D}                  │
 │ own links to nodes 2 and 3     │   │ own links to nodes 2 and 3     │
 └──────────────▲─────────┬───────┘   └───────▲─────────┬──────────────┘
                │         └── executor wake ──┘         │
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

### Ownership model

The rules of `vsr.h` hold unchanged: an accepted event lends its whole
graph under its lease until the RELEASE, and an emitted op pins its graph
until its completion. The engine adds three things.

- **Slabs.** The payload pool is a caller-supplied, page-aligned region of
  `slabs` slabs of `slab_bytes`. It is registered with the executor as one
  buffer region and handed to the kernel through a provided-buffer ring
  with incremental consumption. A slab's holders are counted references:
  message and LOAD leases, in-flight send vectors, stream DATA ops,
  stream chunk reads, cold-load and recovery reads, copies of hot LOAD
  results, the caller (`vsr_io_slab_acquire`), link send slabs, reassembly
  and snapshot staging (`src/io/pool.h`). The pool has at most 32768
  slabs, the limit of a provided-buffer ring. The store copies records
  into its own tail ring, so a STORE pins a received slab only until its
  record is packed. A LOAD answered from that ring is copied back out of
  it, so no lease points into the ring (decisions/hot-load-copies). A slab
  whose references reach zero, once the kernel has left it, is FREE and
  goes back to the ring at the next prepare, unless it is needed to keep
  the provision floor (invariant 8).
- **Leases.** Invariant 6: the `VSR_IO_LEASE_ENGINE` bit decides whether
  a RELEASE op is executed by the engine or forwarded to the caller.
- **user_data.** The top byte is the owner tag, `VSR_IO_OWNER`. The engine
  uses `vsr_io_options.owner` and the caller any other tag, so one
  executor serves both in one loop. Below its tag the engine packs a kind,
  a slot index into a fixed per-engine table, and a generation that
  rejects stale completions (`src/io/slots.h`).

```
 user_data, 64 bits
 ┌───────┬───────┬──────────────┬──────────────┐
 │ owner │ kind  │ index        │ generation   │
 │ 8     │ 8     │ 24           │ 24           │
 └───────┴───────┴──────────────┴──────────────┘
 owner = the engine's tag or the caller's; the caller owns the layout below its tag
 engine kinds: listen, connect, recv, send (its NOTIF shares the slot),
   shutdown, write, flush, superblock, load, file, clients, stream, files
   (a peek kind is reserved and never issued)
 the PROVIDE record holds no slot: it completes only when it fails
```

### One PREPARE through the mechanics

A backup receives a PREPARE whose frame lies inside one slab S:

```
 peer TCP ──▶ RECV multishot CQE {buffer_id -> slab S, length}
                │
                ▼  frame carved and decoded in place, no copy
   link ──▶ MESSAGE event {headers decoded into a region,
                           bodies are spans into S,
                           engine lease L = a reference on S}     S.refs = 1
                │
                ▼  (step 2, inside vsr_io_poll)
   vsr core ──▶ STORE {APPEND: entry bodies are spans into S}
            ──▶ SEND  {PREPARE_OK}
            ──▶ APPLY {entries: spans into S}                     pins S
                │
   ┌────────────┼──────────────────────────────────────────────────┐
   │ STORE ──▶ store: record copied into the tail ring (block-     │
   │           aligned, registered) and indexed; COMPLETE(STORE)   │
   │           queued at once (readable)                           │
   │           (prepare, step 3) ──▶ WRITE FIXED_BUFFER of the     │
   │           packed range; its CQE only advances written/durable │
   │ SEND  ──▶ link: queued for the node, coalesced at prepare     │
   │           ──▶ SEND VECTORED {frame header in the send slab,   │
   │               body spans}, flags by the send rule             │
   │           COMPLETE(SEND, OK) once the kernel no longer reads  │
   │           the bytes: the result, or the NOTIF of a zero-copy  │
   │           send                                                │
   │ APPLY ──▶ returned by vsr_io_poll ──▶ caller reads spans in S │
   │           ──▶ vsr_io_submit(COMPLETE(APPLY, results))         │
   └────────────────────────────────────────────────────────────────┘
                │
   later: the core emits RELEASE(L) ──▶ S.refs--
          S is FREE once the kernel has left it and refs reach 0
```

The STORE completes when its record is packed, before the write
(decisions/store-completes-before-write); [store.md](store.md) says when a
STORE is held instead.

### Receive path

Every link runs one multishot RECV with buffer selection from the engine's
provided-buffer group. A frame that lies within one slab is carved and
decoded in place: it is zero copy all the way to the core, the application
and any forwarded send. A frame that straddles slabs is copied once into a
fresh reassembly slab (decisions/held-runs). Large slabs and incremental
consumption make that rare.

When the pool runs dry the kernel stops delivering, which is the intended
backpressure toward peers: TCP flow control does the rest. A RECV that
ends with `-ENOBUFS` is re-armed once the ring holds a buffer again.

A frame that its header check, its CRC or the link's state refuses closes
the link. A MESSAGE whose `from` is not authorized for the link's node,
that names no replica of this engine, or that is shorter than its envelope
is dropped and counted in `vsr_io_stats.frames_rejected`. A MESSAGE whose
replica has no free decode region stays in its slab and is retried at
every poll; a peer link that would hold more than `VSR_IO_LINK_HELD` (8)
runs of undelivered bytes is closed with `-ENOBUFS`.

A frame fits one slab (invariant 7). `slab_bytes` less framing is
therefore the cluster's largest message and, through the core's
`message_bytes`, its largest command. The decoder reads through a
boundary-aware cursor (`src/io/cursor.h`), so a frame spanning slabs
would change no contract (open/codec-multi-slab-frames).
[link.md](link.md) holds the framing and the held runs.

### Send path

- Each node has a bounded queue of pending core SEND ops,
  `vsr_io_limits.link_queue` entries. Several links to a node may exist;
  the carrier link drains the queue (decisions/carrier-link-rule).
- At prepare the messages queued for a node are gathered into one vectored
  send of at most `send_coalesce_bytes` and `VSR_IO_SEND_VECTORS` vectors.
  Frame headers are written into a pool slab the link owns, its send slab;
  bodies are referenced where they live. A message that does not fit
  continues in the next send, since the connection is a byte stream.
- One kernel send is in flight per link, because two sends on one socket
  may complete out of order. Up to `VSR_IO_LINK_SENDS` (4) sends of a link
  may await their NOTIF.
- The flag rule is exact (decisions/send-flag-rule). A send whose vectors
  all lie in the pool (frame headers, received bytes, caller bytes in
  taken slabs) goes `SEND_ZERO_COPY | VECTORED` with `FIXED_BUFFER` on the
  pool's region. A send with any vector outside the pool (the tail ring,
  the core arena, caller memory) goes zero-copy without `FIXED_BUFFER`,
  which pins the pages per send, when its bytes reach `zero_copy_bytes`,
  and as a plain vectored SEND below. A socket that refuses zero copy
  (`-EOPNOTSUPP`, as on `AF_UNIX`) gets plain sends from then on.
- An application whose request bodies are hot, such as a database
  submitting its own pages, places them in slabs it takes with
  `vsr_io_slab_acquire`, so the primary's hottest send is a fixed-buffer
  one (decisions/send-memory-and-lent-slabs).
- A SEND waits in the queue while its node is being dialed or
  handshaken. A full queue completes the oldest message not yet on the
  wire with RETRY, or the new one when every queued message is on the wire
  (decisions/send-queue-rules). A node that is unlinked, unknown or
  unauthorized completes its SENDs RETRY; changing a node's address or
  revoking its authorization closes its links, and their queued sends
  complete RETRY.
- Messages a carrier has put on its stream complete RETRY when it is lost
  or demoted, once its kernel no longer reads their bytes, since the next
  link does not deliver them.
- A completion the engine decides at once, such as a refused SEND's
  RETRY or a malformed op's FAILED, reaches the core the replica's
  `retry_ns` later, through its deferred ring (`complete_now` in
  `src/io/loop.c`), so a refused destination costs one attempt per
  `retry_ns` (open/engine-refused-send-retry-delay). The core coalesces
  retries under its retry timer, so this is bounded and never silent.

### Memory model

The engine has two regions and each replica two more, sized by layout
functions and supplied by the caller:

```
 vsr_io_layout(options)                     vsr_io_replica_layout(io, options)
 ┌──────── metadata (4 KiB aligned) ──────┐ ┌──────────── metadata ───────────┐
 │ provided-ring memory, slab entries     │ │ core arena (vsr_layout)         │
 │ struct vsr_io                          │ │ seed members, store path        │
 │ listen address copies                  │ │ internal completion ring and    │
 │ slot table                             │ │   deferred completions [ops]    │
 │ deadline set                           │ │ COMPLETE/STOP ring [ops + 1]    │
 │ nodes, authorizations, links,          │ │ caller events [events]          │
 │   send queues [nodes * link_queue],    │ │ MESSAGE ring [regions]          │
 │   send vectors, held runs              │ │ step scratch: events, ops       │
 │ stream tables                          │ │ lease table [regions]           │
 │ forwarded-op ring [ops]                │ │ decode regions [regions]        │
 │ replica table [replicas]               │ │ store bookkeeping (indexes,     │
 │ engine file-slot free list             │ │   segments, extents, queues)    │
 │ vsr_io_run scratch                     │ │ snapshot registry, capture      │
 │ slot clears, PROVIDE buffers           │ │   table, regions                │
 └────────────────────────────────────────┘ └─────────────────────────────────┘
 ┌──────── payload (4 KiB aligned) ───────┐ ┌──── tail (max(block, 4 KiB)) ───┐
 │ slabs[slabs] of slab_bytes: registered │ │ ring [cache_bytes] + 2 super-   │
 │ as ONE region, buffer_region_base      │ │ blocks: registered as region    │
 │                                        │ │ buffer_region_base + 1 + index  │
 └────────────────────────────────────────┘ └─────────────────────────────────┘
```

`struct vsr_io_replica` itself lives in the engine's replica table; the
replica's metadata region holds what it points at. In the replica's
region, `ops` is the core's `operations` limit and `regions` is the core's
`input_leases` plus the engine's `events`.

Capacities derive from `vsr_io_limits`, `vsr_io_store_options` and the
replica's `vsr_limits`. `vsr_io_layout` and `vsr_io_init` check the
engine's; `vsr_io_replica_layout` and `vsr_io_attach` check the replica's.
A capacity that can never be met is `VSR_ELIMIT`.

| Capacity | Value | Where |
| --- | --- | --- |
| Batch | at least 5 records | `engine.c` |
| Decode regions per replica | `input_leases + events` | `replica.c`, decisions/message-and-load-leases |
| Decode region bytes | the largest of a message region, a load region and a snapshot checkpoint copy, rounded up to 16 | `replica.c` |
| Frame limit | `vsr_io_codec_frame_limit(core limits) <= slab_bytes` at attach; `stream_chunk_bytes` + 40 bytes of framing `<= slab_bytes` | `replica.c`, `engine.c` |
| Record limit | `vsr_io_codec_record_limit(limits)`, `<= slab_bytes - 2 * block_bytes` and `<= segment_bytes - header bytes` | `store.c`, decisions/max-record-bytes |
| Segment header bytes | `vsr_io_codec_segment_limit(limits)` rounded up to `block_bytes` | `store.c` |
| Tail region | `cache_bytes + 2 * block_bytes`; `cache_bytes >= write_behind_bytes + 2 * record limit + 2 * header bytes + block_bytes` | `store.c`, decisions/tail-ring |
| Single write | `write_behind_bytes + record limit + block_bytes <= 1 GiB`; `segment_bytes + 2 * block_bytes <= UINT32_MAX` | `store.c`, decisions/no-split-writes |
| Slots | `listeners + 7 * links + streams * (stream_window + 2) + replicas * 16 + 8`. Per link a receive, a shutdown, a connect and 4 sends awaiting NOTIF; per replica 8 writes (the most `inflight_writes` may be; attach refuses more), a flush, a superblock, a load, four file operations and a clients-file chunk | `slots.c`, `engine.c` |
| Deadlines | `links + nodes + 4 * replicas + streams` | `engine.c` |
| Pool reserve | `links + streams * stream_window + 4 * replicas + 1` slabs | `engine.c`, decisions/pool-shares |
| Minimum slabs | `2 * links + streams * (stream_window + 1) + 4 * replicas + 5 + caller_slabs`: the reserve, the ring's `links + streams + 4`, the caller's share | `engine.c` |
| Minimum slabs at attach | the minimum slabs, plus `input_leases + events` of every attached replica, the new one included | `replica.c`, decisions/lease-slabs |
| File slots | at least `listeners + links + streams + 2 * replicas` | `engine.c` |
| Buffer regions | at least `replicas + 1` | `engine.c` |
| Index ranges | `file_slot_base + file_slots <= 2^31`; `buffer_region_base + buffer_regions <= 2^16` | `engine.c` |
| Hard bounds | `slabs <= 32768`; `replicas <= 2^23`; `listen_count <= 8`; slots `<= 2^24`; per replica `input_leases + events <= 2^24` and `inflight_writes <= 8` | `pool.c`, `engine.c`, `slots.c`, `replica.c` |
| Send queue | `link_queue` entries per node | `link.c` |
| Versions table | `max_entries` | `store.c` |
| Client table | the next power of two `>= 2 * max_clients` buckets | `store.c` |
| Snapshot registry | `transfers + 4` per replica | `snapshot.c` |
| Store op queues | `operations` each for held STOREs, SYNCs and LOADs; `3 * operations` completions | `store.c` |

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
                     loop.c       the primitives, op routing, vsr_io_run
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
from the executor itself, `engine.c`, `replica.c` and `loop.c` are the
only I/O files that call the executor (invariant 1). `client.c` uses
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
  detail: the step loop, op routing, admission, replica life cycle, pool,
  slots and deadlines. The table under "Purpose" names the others.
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
  `vsr_io_deinit`, `vsr_io_run`), and in `vsr_io_stats.failure`,
  `vsr_io_node_status.last_error` and `vsr_io_store_status.error`.
- **Fatal executor errors** set `vsr_io_stats.failure`, and `vsr_io_run`
  then returns it before it submits its batch: a failed PROVIDE record, a
  listener with no free file slot (`-ENFILE`), and a listener record that
  fails other than by a cancel, a descriptor shortage or an aborted
  connection. The engine keeps running after one; a caller-owned loop
  reads `vsr_io_stats.failure` itself.
- **Foreign or stale completions** are dropped (invariant 5).
- **Lost links** close. Their messages already on the wire complete
  RETRY; the others wait while the node is redialed, and complete RETRY
  once it is unlinked (see "Send path").
- **Malformed ops.** A STORE, SYNC, RECLAIM or LOAD the store refuses, or
  a LOAD without its read, completes FAILED.
- **Store write errors** fence the replica, or under
  `VSR_IO_WRITE_ERROR_CONTINUE` in replicated mode leave it serving from
  memory; under `VSR_DURABLE` the next SYNC then fails and fences it
  ([store.md](store.md)).
- **Refused events.** `vsr_io_submit` leaves a refused event unconsumed
  with its code; the ready-made loop drops every code but `AGAIN` and
  keeps `AGAIN`. An event the core itself refuses with `EINVAL` at a
  step is dropped and counted: a caller lease goes back through a RELEASE
  op, a MESSAGE's engine lease is freed.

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

- A frame must fit one slab, which caps a transaction's size
  (open/codec-multi-slab-frames).
- `vsr_io_run` drops events refused with `ELIMIT`, so its caller cannot
  answer `LIMIT` (open/engine-run-drops-elimit).
- A failed `submit_and_wait` loses the records the engine built
  (open/engine-submit-failure).
- The pool's reserve does not cover slabs held past their purpose
  (open/engine-pool-reserve-held-slabs).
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
