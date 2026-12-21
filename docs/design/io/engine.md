# Engine

Covers: `src/io/engine.c`, `src/io/engine.h`, `src/io/loop.c`, `src/io/replica.c`, `src/io/pool.c`, `src/io/pool.h`, `src/io/slots.c`, `src/io/slots.h`, `src/io/deadline.c`, `src/io/deadline.h`, `src/io/errors.h`
Contract: `include/vsr-io.h`
Tests: `tests/unit/engine.c`, `tests/unit/engine_tables.c`, `tests/unit/pool.c`, `tests/unit/slots.c`, `tests/unit/deadline.c`, `tests/integration/engine.c`, `tests/integration/kernel_refusals.c`

## Purpose

The engine is `struct vsr_io` and its replicas. It hosts cores, steps them,
carries out the ops it owns (SEND, LOAD, STORE, SYNC, RECLAIM, RELEASE of
its own leases) through the link, stream, store and snapshot modules, and
forwards the rest to the application. It owns the shared tables those
modules plan against:

- the payload pool of slabs (`pool.c`);
- the slot table that turns a record's `user_data` into its owner
  (`slots.c`);
- the deadline set that replaces every kernel timer (`deadline.c`);
- the engine file slots, the forwarded-op ring, the leases and the
  generator.

How the first three work is in [engine-tables.md](engine-tables.md).

The four loop entry points, `vsr_io_complete`, `vsr_io_poll`,
`vsr_io_submit` and `vsr_io_prepare`, are in `loop.c`, with the op routing.
The replica layout, attach, detach and the replica accessors are in
`replica.c`. The engine layout, init, close, deinit, stats, the slab loan,
the node and authorization calls (thin over the link module) and the
helpers the modules call are in `engine.c`. It names no store or snapshot
symbol, so a program that drives only the link and stream modules, with
doubles for the snapshot hooks the stream module calls (`tests/unit/stream.c`),
links without `snapshot.o`.

The architecture and the record seam are outlined in
[io/overview.md](overview.md), and the ownership and memory models in
[io/data-path.md](data-path.md). The borrowed-ring kit and test executor
contract are in [io/uring.md](uring.md). The modules the engine drives have their own
docs: [io/link.md](link.md), [io/stream.md](stream.md),
[io/store.md](store.md) and [io/snapshot.md](snapshot.md).

## Invariants

1. **Pure primitives.** The four entry points, and every module function
   they reach, make no callback and no system call. Only `vsr_io_init`,
   `vsr_io_deinit`, `vsr_io_attach` and `vsr_io_detach` call the registrar
   (decisions/pure-engine-primitives). The engine never calls a record driver.
2. **Every emitted op is routed at once.** A step's update capacity is at
   most the room left in the forwarded ring, so no op waits in a spill
   buffer (decisions/step-loop).
3. **One event order.** Each step offers the store's room when the core needs
   it told, then the internal completions, then the caller's COMPLETE and STOP
   events, then the MESSAGEs, then the caller's other events, then TIME.
4. **No same-poll answer.** A completion the routing decides at once is fed
   to the core no sooner than `retry_ns` later (decisions/step-loop).
5. **The clock never goes back.** `io->now` is the largest time a poll or
   prepare was given. A timer armed while completions are processed counts
   from the next poll's time (decisions/engine-kernel-for-links).
6. **Slab accounting.** `free_count + kernel_count + HELD slabs == slabs`.
   A slab is FREE only when it is out of the ring with no reference. A
   KERNEL slab is never acquired, and the engine never writes it. A HELD
   slab counts as the caller's, an internal user's, a lease's or no one's,
   never as two of them, and the pool keeps a count of each of the three.
7. **Provision floor.** Provision leaves FREE the parts of the reserve, of
   the caller's share and of the leases' share that internal users, the
   caller and leases do not hold (decisions/pool-shares,
   decisions/lease-slabs).
8. **Completions reach a module only through a live slot.** A completion
   whose owner tag, index, kind or generation does not match a live slot
   is dropped and counted in the slot table.
9. **A lease is freed once.** A RELEASE frees an engine lease only while
   it is LEASED. A RELEASE of a QUEUED, FREE or older id is ignored and
   counted (decisions/routing-details).
10. **Deadline order.** Due entries pop by time, then by handle, so by kind,
    then by index. An owner that re-arms from the drain arms strictly after
    `now` (decisions/deadline-tie-break).
11. **A file slot is reused only empty.** An engine file slot returns to the
    free list only empty: never installed, closed with `FIXED_FILE`, or, when
    it may still hold a file, once a `FILES_UPDATE` that empties it succeeds.
    A failed one is made again first (decisions/link-descriptor-takeover and
    decisions/errno-classes).
12. **Nothing is torn down under the kernel.** Detach waits for every
    record and every forwarded op of the replica. The caller detaches all
    replicas before closing. `closed` requires all operation slots free,
    all listeners and links FREE, no active stream, no accepted descriptor
    awaiting a `CLOSE`, and no slot clear queued or waiting to retry
    (decisions/detach-and-close).
13. **Rail descriptors are borrowed.** A forwarded rail's descriptor
    (for example a STATUS copy) lives in the forwarded ring. The caller
    uses it before calling into the engine again, except for the status
    accessors (decisions/no-application-callbacks).

## How it works

### Sizing and memory

`vsr_io_layout` and `vsr_io_replica_layout` plan the regions with checked
arithmetic, and init and attach carve them by the same plan. Nothing grows
afterwards. The plan refuses malformed options with `EINVAL` and
capacities it can never meet with `ELIMIT`. The sizing rules are in
`include/vsr-io.h`:

- at least `2 * links + streams * (stream_window + 1) + 4 * replicas + 5 +
  caller_slabs` slabs (decisions/pool-shares), at most 32768;
- `slab_bytes` a multiple of the 4096-byte page, holding a stream chunk
  and its framing (decisions/engine-kernel-limits);
- at least `2 * replicas + listen_count + links + streams` file slots,
  ending at or below 2^31 (a slot is an `int32_t`), the `2 * replicas` the
  stores' own ("Engine file slots"), and `replicas + 1`
  buffer regions, ending at or below 2^16;
- `batch` at least 5 (`VSR_IO_ENGINE_BATCH_MIN`), at most
  `VSR_IO_LISTENERS_MAX` (8) listen addresses and 2^23 replicas.

A replica's plan adds its own: at most `VSR_IO_LEASE_REGIONS_MAX` (2^24)
decode regions, and the core's and the store's verdicts on their options.
At init and attach, a region smaller than its plan is `ELIMIT`, a
misaligned one `EINVAL`. Attach also needs a slab in the pool for every
decode region (decisions/lease-slabs). `vsr_io_replica_layout` sees no
engine, so it does not check that.

The engine's metadata region, page aligned, holds in order:

1. the pool's bookkeeping, its provided-ring memory first;
2. `struct vsr_io` and the listen address copies;
3. the slot table and the deadline set;
4. the link and stream tables;
5. the forwarded-op ring (`limits.ops`) and the replica table;
6. the engine file-slot free list and each slot's mark (its part, and
   whether its last clear failed);
7. the queued slot clears and the `PROVIDE` record's buffers.

A replica's metadata region holds, in order:

1. the core's arena;
2. the seed members and the store directory path, copied;
3. the internal completion ring and the deferred ring (`operations`
   each);
4. the priority ring (`operations + 1`) and the events ring
   (`limits.events`);
5. the MESSAGE ring (one entry per region);
6. the step scratch: an event array that takes every ring plus TIME, and
   `operations` ops;
7. the lease table and the decode regions;
8. the store's and the snapshot module's bookkeeping.

There are `input_leases + events` decode regions, each the largest of a
decoded MESSAGE, a LOAD result and a snapshot checkpoint copy, rounded up
to 16 bytes (decisions/message-and-load-leases). The tail region is the
store's ring and superblocks, registered as buffer region
`buffer_region_base + 1 + replica index`.

### The application boundary

The application speaks the core's vocabulary
(decisions/no-application-callbacks). `struct vsr_io_op` is a
`struct vsr_op` plus its replica and a kind, and `struct vsr_io_event` is
a `struct vsr_event` plus the same.

- Kind `VSR_IO_OP_CORE` carries a core op verbatim, with the pin and
  completion rules of `vsr.h`. The caller completes it with a CORE event of
  type COMPLETE and the same id. The engine forwards APPLY, READ_READY,
  every SNAPSHOT_* op, REPLY (with the caller's route in `arg`), RELEASE
  of caller leases and any op type it does not know. It never copies a
  forwarded op's data.
- The engine consumes SEND, LOAD, STORE, SYNC, RECLAIM and RELEASE of its
  own leases. The snapshot ops go to the snapshot module first, which
  forwards them once its half is under way (decisions/joint-snapshot-ops;
  [io/snapshot.md](snapshot.md)).
- The other kinds are rails. `HANDSHAKE`, `STREAM_SERVE` and `STREAM_DATA`
  need a completion. `STREAM_END`, `STREAM_WRITTEN`, `STATUS` and
  `LINK_WANTED` are informational. A rail's descriptor lives in its ring
  entry, so `op.data` points into the ring (invariant 13).

Submission is local (decisions/no-client-facing-surface). REQUEST,
CLIENT_QUERY, READ, CHECKPOINT and STOP go in under the caller's leases;
REPLY, READ_READY and RELEASE of those leases come out. A read is a local
event: the caller submits READ with its barrier and its own cookie, gets
READ_READY with the fence, evaluates at `fence.applied`, completes the op
and answers its client on its own connection. Query payloads never reach
the engine.

```text
 client -- read {query} --> application (its own protocol)
                              | READ event, id = its cookie
                              v
                            core --> READ_READY {fence}
                              | (vsr_io_poll)
                              v
                            application evaluates at fence.applied,
                            completes READ_READY, answers its client
```

The one public helper is the slab loan, `vsr_io_slab_acquire` and
`vsr_io_slab_release` (decisions/helpers-deferred,
decisions/send-memory-and-lent-slabs).

### The caller's loop

The caller reaps completions and routes the engine's to `vsr_io_complete`
by owner tag. It polls, handles forwarded ops and submits events until no
more work is runnable. It calls `vsr_io_prepare` to gather an engine batch
and the next deadline, then submits the records and waits as appropriate.
[io/overview.md](overview.md) shows one iteration. The caller owns scratch
arrays, the clock and the wait, and handles any refusal reported by its
submission driver. `vsr_io_submit` takes only a prefix, so the caller also
keeps ownership of events and leases that were not accepted. The caller
puts CORE COMPLETE and STOP before all other queued events, in arrival
order within each group. Otherwise a request at the head of the retained
suffix can prevent the caller from offering the completion that would
make room for it (decisions/caller-event-rings).

### vsr_io_complete

Completions carry no clock. `vsr_io_complete` sets `deadlines.rebasing`
for the call and dispatches each record:

1. The `PROVIDE` record's `user_data` (no slot) completes only on failure,
   which is fatal: `stats.failure` takes its result
   (decisions/pool-review-rules).
2. `vsr_io_slots_resolve` finds the slot, or drops the record (invariant
   8).
3. By slot kind: LISTEN, CONNECT, RECV, SEND and SHUTDOWN go to
   `vsr_io_links_complete`; WRITE, FLUSH, SUPER, LOAD and FILE to
   `vsr_io_store_complete`; CLIENTS to `vsr_io_snapshots_complete`; STREAM
   to `vsr_io_streams_complete`; FILES to `vsr_io_engine_files_complete`.
   A store or snapshot record whose replica is no longer attached, or a
   kind the engine never issues, is consumed and ignored.

The module consumes its own slot, since it knows what MORE and NOTIF mean
for its record (decisions/engine-kernel-for-links). Nothing steps a core
here: every effect is queued for the next poll. A decision taken here uses
`io->now`, and the deadlines armed here are marked so that the next poll
or prepare moves them by the time that passed (invariant 5).

### vsr_io_poll

`now_ns` at or above `VSR_NO_DEADLINE` is `EINVAL`. Then:

1. `vsr_io_engine_advance(now)`: the marked deadlines move by
   `now - io->now`, and `io->now` becomes `max(io->now, now)`. The poll
   then clears the forwarded ring's overflow mark.
2. The due deadlines pop. LINK and DIAL go to `vsr_io_links_deadline`,
   STREAM to `vsr_io_streams_deadline`. CORE, FLUSH, SYNC and CAPTURE need
   no dispatch: TIME, the store's poll and the snapshot module's poll
   check their own.
3. `vsr_io_links_poll` and `vsr_io_streams_poll`.
4. Per attached replica, STOPPED included:
   1. the store's and the snapshot module's polls, and between them the
      INSTALL that the store asks for;
   2. the deferred completions that are due move into the internal ring;
   3. while OPENING or RUNNING, the step loop; when it makes room for a
      MESSAGE and a link keeps bytes back, the poll reports MORE, so the
      next one delivers them;
   4. the two polls again, so an op just routed starts at once; completions
      they queue make the poll report MORE, unless the replica is STOPPED;
   5. a STATUS if one is pending.
5. The forwarded ring is copied into `ops`, up to `capacity`. The flags
   are `MORE` when ops are left, a producer found the ring full or a step
   loop was cut short, and `OUTPUT_FULL` when `ops` filled with ops left.

**The step loop.** Each step:

1. drains the store's completions into the internal ring;
2. stops with MORE when the forwarded ring is full or 256 steps were taken;
3. builds the event array in the order of invariant 3 (ROOM and CLIENT_ROOM as
   [store-room.md](store-room.md) "The engine's part" says; TIME until it was
   consumed once in this poll; a queue that sits out is left out);
4. calls `vsr_step_many` with a capacity of `min(operations, room)`;
5. consumes the accepted prefix: events dequeue, and a queued engine lease
   (a MESSAGE, a LOAD result, a checkpoint) becomes LEASED;
6. routes every op of the update, marks STATUS pending on
   `STATE_CHANGED`, and arms the replica's CORE deadline at
   `update.deadline_ns`.

Then, when `vsr_step_many` returned an error and so refused the event at
`consumed`:

- TIME: TIME ends for this poll.
- an internal completion (an engine or module bug): dropped, its lease
  freed.
- a MESSAGE: dropped, its lease freed, counted in `frames_rejected`.
- a caller event: dropped, and its lease returns through a RELEASE op
  (the event stays while the ring has no room for it, and the poll reports
  MORE).

Each drop is counted in `events_rejected` and in the replica's
`rejected`.

When the core reports `INPUT_BLOCKED` at a MESSAGE or a caller's other
event, that queue sits out the rest of the poll while the others, TIME
included, go on. Blocked at an internal completion, a priority event or
TIME, the replica's steps end for this poll without MORE. The loop also
ends when a step consumed nothing, emitted nothing and reported no MORE,
or when there is no event left to offer and the last step reported no
MORE.

Completions and STOP come first because the core reserves capacity for
them and they release resources. TIME comes last, so a message in the same
batch (a heartbeat, say) is seen before the time that would expire its
timer. The core coalesces across the whole array.

### Op routing

`vsr_io_engine_route` takes an update's ops in four passes: every LOAD,
then every STORE, then SYNC and RECLAIM, then the rest in emission order
(decisions/one-client-record-version).

| Op | Route |
| --- | --- |
| SEND | `vsr_io_links_send`. `RETRY`: completed RETRY later. OK: the link module completes it through the internal ring (decisions/send-queue-rules), or RETRY later if a newer SEND evicts it from the node's queue |
| LOAD RECOVERY | `vsr_io_store_open` with the replica's start mode and identity; FAILED later when the store is already open |
| LOAD, STORE, SYNC, RECLAIM | the store; completions come through `vsr_io_store_next_completion`. A malformed op (or a LOAD without data) completes FAILED later |
| SNAPSHOT_CAPTURE, FETCH, SYNC, DROP | the snapshot module; a status it returns completes later with that status, `EINVAL` with FAILED |
| RELEASE of an engine lease | resolved; while LEASED, the lease is freed and its slab reference dropped; otherwise counted in `releases_rejected` |
| REPLY, APPLY, READ_READY, SNAPSHOT_INSTALL, RELEASE of a caller lease, any other type | forwarded verbatim, but for the INSTALL below |

Under RECOVER the engine forwards a `SNAPSHOT_INSTALL` of its own when the
store asks for one, under the op id of the open RECOVERY load: that id is
outstanding and the caller never saw it. The core's first INSTALL is then
completed at once with the caller's status, when it names the same
checkpoint ([store-open.md](store-open.md) "The application's image").

"Later" is `vsr_io_engine_complete_later`: the replica's deferred ring,
due `retry_ns` after `io->now` (invariant 4). The ring holds one entry per
outstanding op, so it never fills, and it is due in order. Prepare's
deadline covers its head.

The temporary Jepsen comparison build copies view messages' identifying
fields into the caller's turn buffer. SEND records queue admission or
refusal, not transmission. A receive record follows peer-envelope checks,
decode and MESSAGE enqueue, not acceptance by the core. The example alone
reads clocks and writes these observations.

### vsr_io_submit

Events are taken in order. The first refusal stops the call with
`*consumed` and its status (decisions/caller-event-rings).

| Event | Action |
| --- | --- |
| CORE, any | `EINVAL` for a replica not attached to this engine or STOPPED, a lease with `VSR_IO_LEASE_ENGINE`, data without a lease or a lease without data |
| CORE TIME, MESSAGE | `EINVAL` |
| CORE COMPLETE of an op the snapshot module forwarded | the module takes it during the call (`EINVAL` if it refuses); the caller's lease returns at once as a RELEASE op (`AGAIN` while the ring has no room) |
| CORE COMPLETE of the engine's own INSTALL | the store takes it during the call; `EINVAL` with data, or when no such INSTALL is out |
| CORE COMPLETE, STOP | the priority ring (`operations + 1`, so a caller within the core's contract never finds it full); a STOP also marks the replica stopping |
| CORE REQUEST | `EINVAL` after a STOP, without data or with a zero client id; else queued, `AGAIN` when full. The core admits its client (decisions/core-admits-clients) |
| CORE CLIENT_QUERY, READ, CHECKPOINT | `EINVAL` after a STOP; else queued, `AGAIN` when full |
| COMPLETE (rail) | by `vsr_io_streams_op_kind(id)`: SERVE to `vsr_io_streams_served`, DATA to `vsr_io_streams_data_done`, else `vsr_io_links_handshake_done`; a stale id is `EINVAL` (decisions/stream-handles-and-op-ids) |
| STREAM_OPEN, STREAM_WRITE, STREAM_CLOSE | `EINVAL` for an OPEN or WRITE without data; else the stream module, whose status stops the call; no RELEASE follows these leases (decisions/stream-op-leases) |
| any other kind | `EINVAL` |

### vsr_io_prepare

`capacity` must be at least 5: the listener chain, which never spans
batches, and the `PROVIDE` record. A smaller one, or `now_ns` at or above
`VSR_NO_DEADLINE`, is `EINVAL`. In order:

1. `vsr_io_engine_advance(now)`, as the poll does.
2. Provision: `vsr_io_pool_provide` moves the FREE slabs above the floor
   to KERNEL and lists them. When it lists any, the last place in the batch
   is set aside for their `PROVIDE` record.
3. `vsr_io_links_prepare`: orphan closes, listener setups (on the first
   call and at their retries) and accepts, dials,
   handshakes, coalesced sends, receives, teardowns
   ([io/link.md](link.md)).
4. `vsr_io_streams_prepare`: file chunk reads.
5. Per attached replica, `vsr_io_store_prepare` then
   `vsr_io_snapshots_prepare`.
6. `vsr_io_engine_prepare_files`: a `FILES_UPDATE` of -1 for every queued
   slot clear.
7. The `PROVIDE` record ends the batch. The ring kit applies it during
   translation, before the caller publishes the batch; the simulation
   applies it before starting the other records. A receive armed in this
   batch sees the buffers (decisions/pure-engine-primitives).

Each step stops when the batch or a table is full, and leaves the rest
queued. `*deadline_ns` is the earliest of the deadline set and every
replica's first deferred completion, or `io->now` when the batch filled,
so the loop comes straight back. It is also `io->now` while a stream waits for
nothing but the next poll, which emits its last ops: a close made after the
poll leaves no slot or deadline that would bring the loop back. A source that then lingers on its link (decisions/stream-close-order)
no longer counts.

### Leases

An engine lease is a decode region plus, when one backs it, a slab
reference (decisions/message-and-load-leases). An empty LOAD result (count
0), the RECOVERY result and a snapshot checkpoint copy hold the region
alone. Its id is
`VSR_IO_LEASE_ENGINE | replica << 40 | region << 16 | generation`, with
bit 63 the engine flag, 23 bits of replica, 24 of region and 16 of
generation, so a RELEASE routes without a lookup.

- `vsr_io_lease_alloc` takes the lowest FREE entry, records the slab,
  bumps the generation, empties the region and makes it QUEUED; it returns
  NONE when every entry is taken. `vsr_io_pool_lease` then moves a slab an
  internal user handed over from the reserve's count to the leases', and a
  received MESSAGE's slab, which may still be KERNEL, starts to count when
  the kernel leaves it.
- A MESSAGE's lease is taken at delivery: `vsr_io_engine_deliver` decodes
  the body into the region with one more reference on the receive slab,
  and returns false when no region is free or `events` MESSAGEs wait (the
  link keeps the bytes), which leaves a region for each completion. A
  body the codec rejects, or one naming another cluster, is dropped and
  counted in `frames_rejected`.
- A LOAD result's lease is taken by the store at completion, over a cold
  read's slab, the slab a hot result was copied into
  (decisions/hot-load-copies), or nothing for an empty or the RECOVERY
  result. The snapshot module takes one for a checkpoint copy
  (decisions/snapshot-op-leases).
- An entry becomes LEASED when a step consumes its event. A RELEASE then
  drops the slab reference and frees the region. The store takes no part.

The caller's leases on STREAM_OPEN and STREAM_WRITE get no RELEASE op:
STREAM_END and STREAM_WRITTEN say their bytes are no longer read.

### Replica life cycle

`vsr_io_attach` refuses with `EINVAL` an engine not RUNNING, a path
outside 1 to 4095 bytes, a misaligned region and a cluster id another
attached replica uses (STOPPED included); with `ELIMIT` more than 8
`inflight_writes`, a frame larger than a slab
(decisions/frame-fits-one-slab) and a region smaller than its plan; with
the core's or the store module's status the options they refuse; with
`EBUSY` a table with no FREE entry; and last, with `ELIMIT`, a pool that
cannot cover the lease regions of the attached replicas and the new one
(decisions/lease-slabs). Then it:

1. registers the tail using the registrar's `update_buffer`. If it fails,
   attach returns its errno without attaching the replica;
2. runs `vsr_init` in the metadata region, and attempts to undo the tail
   registration if that fails;
3. copies the options, the seed members and the path, and carves the
   queues and leases;
4. initializes the store and the snapshot module, disarms the CORE
   deadline, makes the replica OPENING, and sets the pool's leases' share
   for the replicas now attached.

The replica's deadline handles were bound at `vsr_io_init`. An OPENING
replica already takes events and MESSAGEs, and the first poll steps its
core with them and TIME. Its RECOVERY LOAD opens the store
([io/store.md](store.md)), and the first STATUS makes the replica RUNNING
(decisions/replica-life-cycle).

A submitted STOP marks the replica stopping. From then on submit refuses
its REQUEST, CLIENT_QUERY, READ and CHECKPOINT, and
`vsr_io_engine_replica` no longer resolves it: inbound MESSAGEs are
dropped and counted by the link module, and its files are not served.
The caller's other events still queued meet the stopping core's refusal
and are dropped as above, since the STOP, in the priority ring, reaches
the core first. The STATUS that reports STOPPED makes the replica
STOPPED, and a STOPPED replica is never stepped again.

`vsr_io_detach` is `EINVAL` for a FREE entry, and `EBUSY` until the
replica is STOPPED, no forwarded op names it, its store has no packed
bytes left to write (unless the store is not READY or has latched an
error), and no deferred completion waits. Then `vsr_io_snapshots_close`
and `vsr_io_store_close` must both succeed, in that order: each is
`EBUSY` while work of its own is in flight (a record, and for the
snapshot module a serve, a writer or a reader). A snapshot module closed
by a detach that the store then refuses stays closed, and the next
detach finds it so. Then detach:

1. queues the clear of the log's slot and the directory's (the snapshot
   module queued its files');
2. frees the leases of the queued MESSAGEs and completions, empties the
   caller's two rings without a RELEASE op, and frees every engine lease
   left;
3. asks the registrar to unregister the tail, ignoring its result, disarms the
   replica's four deadlines, frees the entry, and sets the pool's leases'
   share for the replicas left.

The store's close completes none of its queued core ops. None is left,
which debug builds assert: a core is STOPPED only with every op completed,
and the engine fed every completion queued before that STATUS. The core
stays in the caller's region for `vsr_deinit`, and `vsr_io_replica_core`
still returns it. `vsr_io_replica_status` zeroes both statuses for a
detached replica, and `vsr_io_replica_find` resolves an attached one by
cluster and replica id.

### Close and deinit

The caller drives STOP for each replica and detaches all replicas before
calling `vsr_io_close`, which otherwise returns `EBUSY`. Its first
successful call makes the engine CLOSING and shuts the links and then the
streams down, in an order that does not matter
(decisions/stream-early-ends). It returns OK without waiting for teardown.

Close, poll, prepare and completion processing check whether every operation
slot is free, all listeners and links are FREE, no stream is active, no
accepted descriptor is waiting for its `CLOSE` record, and no file-slot
clear is queued or waiting to retry. Once prepared, an accepted descriptor's
`CLOSE` holds an operation slot until its completion. When all these
conditions hold, the engine is CLOSED and `vsr_io_stats.closed` is set
(decisions/detach-and-close). The caller keeps driving until then.

`vsr_io_deinit` is `EBUSY` until the engine is closed and all replicas are
detached. It asks the registrar to unregister the buffer ring and the
pool region, attempts both even on error, and returns the first error. It
marks the ring's slabs as reclaimed in its own bookkeeping either way
(`vsr_io_pool_ring_lost`). This does not establish that a failed unregister
released kernel access. The caller must also complete, or cancel and reap,
any other I/O that can touch memory it will free. Asynchronous ring close
is not a substitute for that drain.

### STATUS and stats

A STATUS op goes out once per poll in which a step reported
`STATE_CHANGED`, or what the store's status says of its open changed
([store-open.md](store-open.md)). Reaching STOPPED is a change of state, and
no STATUS follows that one. It carries its own copy of `vsr_get_status` in
its ring entry. If the ring is full, it stays
pending and the poll reports MORE.

`vsr_io_get_stats` copies `io->stats`, which the modules count into
directly, and fills `replicas`, `links`, `links_pending`, `streams`,
`slabs_free` and `closed` from the tables, and `waiting` from
`vsr_io_engine_waiting`: a listener's environment errno, else the slot
clears' (decisions/errno-classes). `releases_rejected`, `events_rejected`
(events the core refuses), the replica's `rejected` and the slot table's
`rejected` are internal counters the unit tests read.

### Engine file slots

The engine owns the registered file slots `[file_slot_base, file_slot_base
+ file_slots)`, reusing the last freed slot first, then advancing a
high-water mark.

Of `file_slots`, `2 * replicas` are the stores', for each replica's
directory and log (`vsr_io_engine_store_slot_alloc`). Every other user
(listeners, links, streams, snapshot files) takes from the rest through
`vsr_io_engine_slot_alloc`, which returns none once the others hold
`file_slots - 2 * replicas`. Each slot is marked with its part and counted
in it until it is back on the free list, its clear included. So a store
always finds a slot, except while a detached replica's are still being
cleared (open/engine-snapshot-files-share-slots says what stays shared).

A slot known to be empty (never installed, or closed with `FIXED_FILE`)
goes back through `vsr_io_engine_slot_free`. One that may still hold a file
goes through `vsr_io_engine_slot_clear`: the next prepare empties it with a
`FILES_UPDATE` of -1 (slot kind FILES), and its success (result 1) frees
the index. A failed clear (below 1; 0 counts as `-EINVAL`) is classified
(decisions/errno-classes): a programming errno sets `stats.failure`;
otherwise the slot stays off the free list and waits, with the round's
other failed clears, for the CLEAR deadline, one `vsr_io_engine_backoff`
away (attempts count the rounds in a row), which queues them again. An
environment errno shows in `stats.waiting` until no failed clear is left.
`vsr_io_engine_slot_clearing` is true while a clear is queued, in flight or
waiting.

### Entropy

`vsr_io_init` copies `vsr_io_options.seed[4]` and seeds a xoshiro256\*\*
generator from it, normalizing an all-zero seed to a nonzero state.
`vsr_io_engine_random` draws link nonces, snapshot IDs and the store's
generation from it (decisions/engine-entropy). The values serve freshness,
not secrecy. Identical seeds replay the sequence; the caller supplies fresh
entropy on each init where repeated values matter.

## Edges

- **Core** (`include/vsr.h`): the engine is a driver. It honours the
  core's event order, its pin and completion rules, and its STOP contract.
- **I/O host** ([io/uring.md](uring.md)): the caller drives the loop and
  exchanges records with the engine. Init requires `update_buffer` and
  `buffer_ring` in the registrar, installs the pool region and then the
  provided-buffer ring, and attempts to clear the region if ring registration
  fails. Attach and detach use `update_buffer` for the store tail. Run-time
  registration goes out as `FILES_UPDATE` and `PROVIDE` records.
- **Link module** ([io/link.md](link.md)): it plans sends, receives and
  handshakes, consumes its own slots, delivers MESSAGEs through
  `vsr_io_engine_deliver` after checking the sender's authorization
  (decisions/message-refusals), and arms LINK and DIAL deadlines.
- **Stream module** ([io/stream.md](stream.md)): its rails complete
  through submit by op id, and the poll dispatches its STREAM deadlines.
- **Store** ([io/store.md](store.md)): it receives the store ops and the
  RECOVERY LOAD, returns completions through `next_completion`, says what it
  has room for, allocates LOAD leases, and polls its own FLUSH and SYNC
  deadlines.
- **Snapshot module** ([io/snapshot.md](snapshot.md)): it takes the
  snapshot ops, forwards them, takes the caller's completions during
  submit, and arms its CAPTURE deadline.
- **Simulation** (`include/vsr-sim.h`): a caller can use the current node's
  `vsr_sim_registrar` for the engine lifecycle and its executor for record
  execution. Neither changes how the caller drives the engine.

## Failure handling

- **Fatal.** A failed `PROVIDE`, or a programming errno on listener setup,
  ACCEPT or a slot clear, sets `stats.failure`. The caller checks it; a
  submission or wait error from the driver is not an engine failure.
- **Errno classes.** A listener or a slot clear that meets a shortage or an
  environment errno retries after `vsr_io_engine_backoff`, and an environment
  one is shown in `stats.waiting` (decisions/errno-classes).
- **Refused by the core.** An event the core refuses is dropped and
  counted, with its lease returned or freed. It is never retried for ever.
- **Malformed ops.** A malformed op completes FAILED, and a refused or
  evicted SEND completes RETRY, `retry_ns` later.
- **Stale input.** Stale completions and stale RELEASEs are counted and
  ignored. A bad caller lease or event is `EINVAL` at submit, as is a
  missing argument at any entry point and a time at or above
  `VSR_NO_DEADLINE` at poll or prepare.
- **Setup failures.** Init and attach return a failed registration's
  errno. Rollback that clears a prior registration is attempted as
  described above; its result does not replace the original error. A ring
  backing region not aligned to the kernel page size fails buffer-ring
  registration (`vsr_io_init` requires 4096-byte alignment itself;
  decisions/engine-kernel-limits).
- **Busy teardown.** Detach and deinit return `EBUSY` while work is
  outstanding, and close leaves the engine CLOSING until teardown drains
  ("Close and deinit").
- **Assertions.** Invariant checks trap (`__builtin_trap`) in debug builds
  and compile out with `NDEBUG`: the library links nothing beyond the
  `mem*` functions.

## Tests

- `tests/unit/pool`, `tests/unit/slots` and `tests/unit/deadline`:
  [engine-tables.md](engine-tables.md) "Tests".
- `tests/unit/engine_tables`: the metadata layout against an independent
  computation, init and teardown with only the two registrar callbacks,
  missing-callback refusals and registration rollback, seed replay and
  all-zero normalization, caller slabs, the forwarded ring, leases, engine
  file slots and failed clears, internal completions and MESSAGE delivery.
- `tests/unit/engine`: the public primitives over the simulated executor. It
  covers routing order and kinds, attach (the pool's rule: one slab short,
  a second replica, a STOPPED one, the leases' share), entry and submit
  errors, refused events, the store's room (`test_room_first`), the bound on
  queued MESSAGEs (`test_queued_messages`),
  the INSTALL of a recovery (`test_image_*`), STATUS and the poll's flags,
  groups, capture, the stores' file slots,
  streams, busy attach and detach, a replica lifecycle with the direct
  simulated registrar (`test_sim_registrar`), prepare's order, stale completions,
  EXTERNAL handshakes, listener teardown (`test_close_listener`), stream
  admission and cancellation of only the admitted prefix
  (`test_stream_open_prefix`), prepare's deadline after a close while a stream
  dials (`test_close_deadline`), a small ring, stream timers, redial, a view
  change, replicated flushes, and purity
  (`tests/lib/pure_executor` around every primitive).
- `tests/integration/engine`: real engines, cores and stores on simulated
  nodes. It covers attach modes, a group's life cycle, the client limit, close
  ordering, the minimum pool, a stream of commits received with the
  pool at the rule's minimum, a lagging peer's hot LOG result kept in the
  log cache while the tail ring wraps, full node queues, a learner down, a
  backup down for several batches of commits, write errors and two groups on
  one set of engines, each checked against the cluster's history.
- `tests/integration/kernel_refusals`: the sweep of
  decisions/errno-classes over a group of three engines. Each errno of the
  shortage and environment lists fails the link, listener and slot-clear
  records of every node for a span; these faults do not set `failure`,
  `waiting` never shows a shortage, and the group answers again. Links come
  back within the bound of [link.md](link.md) "Dialing and LINK_WANTED", and
  a programming errno on a listener's setup sets `failure`. The test also
  refuses submissions in the test driver, separately from engine errors.

## Known limits

- At the file-slot minimum, the snapshot module's files can take the slots
  a link's takeover or a stream needs
  (open/engine-snapshot-files-share-slots).
- The reserve does not cover slabs held past their purpose
  (open/engine-pool-reserve-held-slabs).
- A replica attached again with more leases can find too few FREE slabs
  for its LOADs at first (open/engine-reattach-larger-leases).
- Times recorded in completions are the previous poll's
  (open/link-completion-recorded-times).
- A refused SEND completes only after `retry_ns`
  (open/engine-refused-send-retry-delay).
- A REQUEST the core refuses gets no REPLY
  (open/engine-refused-request-no-reply).
- A replica can reach STOPPED with caller events still queued, and detach
  drops their leases without a RELEASE
  (open/engine-stopped-queued-events).
- No test reaches the skip after a blocked MESSAGE
  (open/test-engine-input-blocked-skip).
- No public atomic-publish helper (open/engine-atomic-publish-helper), and
  no tuning for the motivating SQLite application
  (open/engine-sqlite-tuning).
