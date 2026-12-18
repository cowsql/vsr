# Engine

Covers: `src/io/engine.c`, `src/io/engine.h`, `src/io/loop.c`, `src/io/replica.c`, `src/io/pool.c`, `src/io/pool.h`, `src/io/slots.c`, `src/io/slots.h`, `src/io/deadline.c`, `src/io/deadline.h`, `src/io/errors.h`
Contract: `include/vsr-io.h`
Tests: `tests/unit/engine.c`, `tests/unit/engine_tables.c`, `tests/unit/pool.c`, `tests/unit/slots.c`, `tests/unit/deadline.c`, `tests/integration/engine.c`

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

The four loop entry points, `vsr_io_complete`, `vsr_io_poll`,
`vsr_io_submit` and `vsr_io_prepare`, and the ready-made loop `vsr_io_run`
are in `loop.c`, with the op routing. The replica layout, attach, detach
and the replica accessors are in `replica.c`. The engine layout, init,
close, deinit, stats, wake, the slab loan, the node and authorization
calls (thin over the link module) and the helpers the modules call are in
`engine.c`. It names no store or snapshot symbol, so a program that
drives only the link and stream modules, with doubles for the snapshot
hooks the stream module calls (`tests/unit/stream.c`), links without
`snapshot.o`.

The architecture and the executor seam in outline are in
[io/overview.md](overview.md), and the ownership and memory models in
[io/data-path.md](data-path.md). The executor and its contract are in
[io/uring.md](uring.md). The modules the engine drives have their own
docs: [io/link.md](link.md), [io/stream.md](stream.md),
[io/store.md](store.md) and [io/snapshot.md](snapshot.md).

## Invariants

1. **Pure primitives.** The four entry points, and every module function
   they reach, make no executor call and no system call. Executor calls
   happen only in `vsr_io_init`, `vsr_io_deinit`, `vsr_io_attach`,
   `vsr_io_detach`, `vsr_io_wake` and the loop
   (decisions/pure-engine-primitives).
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
11. **A file slot is reused only empty.** An engine file slot that may still
    hold a file returns to the free list only when the `FILES_UPDATE` that
    empties it completes (decisions/link-descriptor-takeover).
12. **Nothing is torn down under the kernel.** Detach waits for every
    record and every forwarded op of the replica, and close reports
    `closed` only when every slot is free and no slot clear is queued
    (decisions/detach-and-close).
13. **Forwarded data lives one call.** A forwarded op's data (a rail
    descriptor, a STATUS copy) stays valid until the caller's next
    `vsr_io_complete`, `vsr_io_poll` or `vsr_io_submit`
    (decisions/ready-made-loop).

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
  ending at or below 2^31 (a slot is an `int32_t`), and `replicas + 1`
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
6. the engine file-slot free list;
7. `vsr_io_run`'s scratch: records and completions (`batch` each), ops
   (`ops`) and events (`ops + events`);
8. the queued slot clears and the `PROVIDE` record's buffers.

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

### The loop

One iteration, as `include/vsr-io.h` gives it: reap, and pass the engine's
completions (by owner tag) to `vsr_io_complete`; poll, step and submit
until nothing moves; prepare, and add the caller's records; block in
`submit_and_wait` until the deadline.

When `submit_and_wait` returns an errno, its class decides
(decisions/errno-classes). A programming errno stops the loop. Any other
refused the records from `*taken` on: the loop keeps them, in order, less
the `PROVIDE` records when `*taken > 0` (those ran first). It then makes
one call with no records, `want` 1 and the deadline `now +
vsr_io_engine_backoff(n)` after the n-th refusal in a row, which ends at
the first completion, a wake or the deadline. The iterations after it reap,
poll, step and submit as usual but don't prepare, nor take the caller's
records: each offers the kept records first and alone, with the deadline
`now`, until a call takes them all. A prepare would rewrite
`io->provide_buffers`, which a kept `PROVIDE` record points at. A record
kept back is otherwise only delayed: every module waits for its record's
completion before it reuses what the record names (link invariant 11,
invariant 12), and a record no longer wanted is cancelled by the teardown a
later prepare emits after it.

`vsr_io_run` is that iteration with four optional hooks, `complete`,
`step`, `prepare` and `refused` (decisions/ready-made-loop). It reads
`now` once per iteration from the executor, then reaps up to `batch`
completions: those
with the engine's owner tag go to `vsr_io_complete` one at a time, the
others to the `complete` hook. It repeats poll, the step hook and submit
until the poll returns no op and no MORE, and the hook adds no event or
submit takes none of them. Events the engine answers `AGAIN` wait, and the
deadline becomes `now`. Each event refused with `EINVAL` or `ELIMIT` goes
to the `refused` hook with that status, then is dropped and counted in
`events_rejected`. The `prepare` hook fills what the engine left of the
batch, and an earlier deadline it returns wins. The wait asks for
`wait_min_complete` completions (1 when zero) and passes `wait_min_ns`. A
refused submission follows the rule above, its records kept at the front
of `io->run_sqes`, where they always fit: they are a part of the batch.
`io->submit_waiting` holds the errno of the last refusal while it is an
environment one, and 0 once a call takes every record. A programming errno
from `submit_and_wait` becomes `stats.failure`. It returns
`stats.failure` once set, or OK once the engine is closed with no replica
attached and an empty batch.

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
   then clears the wake flag and the ring's overflow mark.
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
3. `vsr_io_links_prepare`: listener setup on the first call, dials,
   handshakes, coalesced sends, receives, teardowns
   ([io/link.md](link.md)).
4. `vsr_io_streams_prepare`: file chunk reads.
5. Per attached replica, `vsr_io_store_prepare` then
   `vsr_io_snapshots_prepare`.
6. `vsr_io_engine_prepare_files`: a `FILES_UPDATE` of -1 for every queued
   slot clear.
7. The `PROVIDE` record ends the batch. The executor runs it before the
   batch's other records, so a receive armed in this batch sees the
   buffers (decisions/pure-engine-primitives).

Each step stops when the batch or a table is full, and leaves the rest
queued. `*deadline_ns` is the earliest of the deadline set and every
replica's first deferred completion, or `io->now` when the batch filled,
so the loop comes straight back.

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

1. registers the tail with `update_buffer`, the one executor call;
2. runs `vsr_init` in the metadata region, and undoes the registration if
   that fails;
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
3. unregisters the tail, ignoring the executor's result, disarms the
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

`vsr_io_close` is `EBUSY` while a replica is attached. Its first call makes
the engine CLOSING and shuts the links and then the streams down, in an
order that does not matter (decisions/stream-early-ends). It returns OK at
once. The engine is CLOSED, and `vsr_io_stats.closed` set, when every slot
is free, every link FREE, no stream active and no slot clear left
(decisions/detach-and-close). Each poll, prepare and completion batch
checks. `vsr_io_deinit` is `EBUSY` until then, and then unregisters the
buffer ring and the pool region. It does both whatever the executor
answers, returns the first error, and takes the ring's slabs back either
way (`vsr_io_pool_ring_lost`).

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
clears', else the loop's submission's (decisions/errno-classes).
`releases_rejected`, `events_rejected` (the core's refusals and the events
`vsr_io_run` drops at submit), the replica's `rejected` and the slot
table's `rejected` are internal counters the unit tests read.

### Pool

The payload region is `slabs` slabs of `slab_bytes`, registered as one
buffer region, so a fixed-buffer record for any slab names that region.
A slab id is also its provided-buffer id (16 bits). The pool is a planner:
it decides, and the engine turns its decisions into records.

- **States.** FREE (on the free list), KERNEL (provided to the ring) and
  HELD (`refs > 0`). Holders are message and LOAD leases, in-flight send
  vectors, stream DATA ops, cold and recovery reads, hot LOAD copies, link
  send slabs, snapshot staging and the caller.
- **Receives.** The executor reports no offset. The kernel consumes a
  provided slab from its start, in order, until `BUFFER_MORE` is clear, so
  `vsr_io_pool_recv_begin` returns the slab's `consumed` count as the
  offset, advances it and takes one reference for the frames carved from
  those bytes. `recv_end` records that the kernel left the slab, which is
  FREE once its references drop.
- **Shares.** The engine's reserve is `vsr_io_engine_reserve`: `links +
  streams * stream_window + 4 * replicas + 1`. The caller's share is
  `caller_slabs`. The leases' share is a slab per decode region of every
  attached replica and, while a replica entry is free, everything the
  other shares leave. The ring takes the rest, at least `links + streams +
  4` (decisions/pool-shares, decisions/lease-slabs). `internal_taken`
  counts the slabs internal users hold, and `caller_taken` the caller's. A
  slab counts as a lease's once it is out of the ring with a lease on it,
  until it is FREE.
- **Acquire.** An internal acquire takes any FREE slab. A caller acquire
  fails (`ELIMIT`) once `caller_taken == caller_slabs` or `free_count <=
  max(reserve - internal_taken, 0)`. `vsr_io_slab_acquire` is `EINVAL`
  once the engine is closing.
- **Release.** `vsr_io_pool_caller_release` refuses an id the caller does
  not hold (`EINVAL` from `vsr_io_slab_release`). Otherwise it returns the
  share at once, while other holders keep the slab
  (decisions/pool-review-rules).
- **Starvation.** `starved` records a receive that ended `-ENOBUFS`.
  `was_starved` reports it once the ring holds a buffer again, so the link
  module re-arms its receives. The flag outlives a ring loss.
- **Ring loss.** `vsr_io_pool_ring_lost` returns every KERNEL slab, FREE
  or HELD by its references, and stops provision. The engine calls it at
  `vsr_io_deinit`, after unregistering the ring.
- **Order.** The free list is last in, first out; init hands out slab 0
  first.

### Slots

Every record the engine submits carries `user_data = owner (8) | kind (8)
| index (24) | generation (24)`. The slot table is a fixed array with a
free list, so dispatch is an index, never a lookup.

- A slot is allocated when a record is prepared, with the number of
  completions it expects, and freed when the last one is consumed. A full
  table makes prepare stop.
- `vsr_io_slots_consumed` takes the record's MORE verbatim. A completion
  with MORE never frees the slot; it counts only while more than one is
  expected. A multishot record (one expected) and a zero-copy send (two:
  the result with MORE, then the NOTIF) both free on their final
  completion (decisions/zero-copy-completion-count).
- A zero-copy send refused before the kernel took it completes once,
  without MORE; its module frees the slot with `vsr_io_slots_free`.
- A LINK chain sharing a slot expects one completion per record that
  completes on success. After a failure, the chain's `-ECANCELED` rest may
  find the slot freed, and is stale.
- Freeing bumps the generation, modulo 2^24, so a late completion of a
  recycled slot (a cancelled multishot's last CQE, say) is stale. The free
  list is last in, first out.

The table holds 8 spares, the listeners, 7 per link (receive, shutdown,
connect, 4 sends held until their NOTIFs), `stream_window + 2` per stream
and 16 per replica (8 record writes, flush, superblock, load, 4 file
operations, a clients-file chunk), at most 2^24.

### Deadlines

Every engine timer is an entry of one deadline set (decisions/deadline-set).
Handles are dense per kind, in `enum vsr_io_deadline_kind` order, and bound
at init: LINK per link, DIAL per node, CORE, FLUSH and SYNC per replica,
STREAM per stream, CAPTURE per replica, LISTEN per listen address and one
CLEAR, after the others so that their handles stay. LISTEN, a listener's
retry, goes to `vsr_io_links_deadline`, and CLEAR, the failed slot clears'
retry, to `vsr_io_engine_clears_deadline`. A binary heap keyed by (time,
handle) gives O(log n) arm and disarm and O(1) earliest. Arming
`VSR_NO_DEADLINE` disarms. A pop disarms the entry.

While `rebasing` is set, an arm marks its entry. A disarm, or an arm
outside `rebasing`, unmarks it. `vsr_io_deadlines_rebase(delta)` moves each
marked entry by `delta`, saturating below `VSR_NO_DEADLINE`, and clears
the marks (decisions/engine-kernel-for-links).

### Engine file slots

The engine owns the registered file slots `[file_slot_base, file_slot_base
+ file_slots)`. `vsr_io_engine_slot_alloc` reuses the last freed slot
first, then advances a high-water mark. A slot known to be empty (never
installed, or closed with `FIXED_FILE`) goes back through
`vsr_io_engine_slot_free`. A slot that may still hold a file goes through
`vsr_io_engine_slot_clear`: the next prepare empties it with a
`FILES_UPDATE` of -1 (slot kind FILES), and its completion frees the index,
whatever its result. `vsr_io_engine_slot_clearing` tells a module that a
clear is queued or in flight.

### Entropy and wake

`vsr_io_init` seeds a xoshiro256\*\* generator once with 32 bytes of the
executor's `random`, replacing an all-zero seed with a constant.
`vsr_io_engine_random` draws link nonces, snapshot ids and the store's
generation from it (decisions/engine-entropy). The values are unique, not
secret.

`vsr_io_wake` sets `wake_pending` with a release store, and calls the
executor's `wake`. It is the only cross-thread write into the engine, and
the poll clears the flag with an acquire exchange. Nothing else reads the
flag: the executor's wake ends the loop's wait, and the poll that follows
finds nothing new.

## Edges

- **Core** (`include/vsr.h`): the engine is a driver. It honours the
  core's event order, its pin and completion rules, and its STOP contract.
- **Executor** ([io/uring.md](uring.md)): the engine sees only records,
  completions and the calls of invariant 1. Registration from the four
  entry points goes out as `FILES_UPDATE` and `PROVIDE` records; attach
  and detach register and unregister a tail with `update_buffer`
  directly. `vsr_io_init` requires every executor operation, though the
  engine calls only `now`, `random`, `reap`, `submit_and_wait`,
  `update_buffer`, `buffer_ring` and `wake`.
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
- **Simulation** (`include/vsr-sim.h`): its executor runs the same engine,
  which is why the primitives are pure.

## Failure handling

- **Fatal.** A failed `PROVIDE` sets `stats.failure`, as does a
  programming errno from `submit_and_wait` in `vsr_io_run`, which returns
  it.
- **Errno classes.** Only a programming errno stops the engine. A shortage
  or an environment errno is retried after `vsr_io_engine_backoff`, and an
  environment one is shown in `stats.waiting` (decisions/errno-classes). A
  submission it refuses has its records offered again ("The loop").
- **Refused by the core.** An event the core refuses is dropped and
  counted, with its lease returned or freed. It is never retried for ever.
- **Malformed ops.** A malformed op completes FAILED, and a refused or
  evicted SEND completes RETRY, `retry_ns` later.
- **Stale input.** Stale completions and stale RELEASEs are counted and
  ignored. A bad caller lease or event is `EINVAL` at submit, as is a
  missing argument at any entry point and a time at or above
  `VSR_NO_DEADLINE` at poll or prepare.
- **Setup failures.** A failed registration at init or attach undoes what
  it did and returns the executor's error. A page larger than 4096 bytes
  fails `vsr_io_init` at the buffer-ring registration
  (decisions/engine-kernel-limits).
- **Busy teardown.** Detach and deinit return `EBUSY` while work is
  outstanding, and close leaves the engine CLOSING until every slot is
  free.
- **Assertions.** Invariant checks trap (`__builtin_trap`) in debug builds
  and compile out with `NDEBUG`: the library links nothing beyond the
  `mem*` functions.

## Tests

- `tests/unit/pool`: state transitions, incremental consumption with many
  frames per slab, the reserve, the caller's share and the leases' share,
  starvation across a ring loss, the largest ring of 32768 ids, and a
  randomized holder model checked after every step.
- `tests/unit/slots`: exhaustion, generations, foreign and forged tags,
  multishot, zero-copy counts and their order, refused zero-copy sends,
  chains, and a randomized model.
- `tests/unit/deadline`: the earliest entry against a linear scan of a
  model, pop order and ties, re-arming, edges, and rebase (marked entries
  only, once, saturating).
- `tests/unit/engine_tables`: the metadata layout against an independent
  computation, init and registration over a fake executor, caller slabs,
  the forwarded ring, leases, engine file slots, internal completions and
  MESSAGE delivery.
- `tests/unit/engine`: the public loop over the simulated executor. It
  covers routing order and kinds, attach (the pool's rule: one slab short,
  a second replica, a STOPPED one, the leases' share), entry and submit
  errors, refused events, the store's room (`test_room_first`), the bound on
  queued MESSAGEs (`test_queued_messages`),
  the INSTALL of a recovery (`test_image_*`), STATUS and the poll's flags,
  groups, capture,
  streams, busy attach and detach, prepare's order, stale completions,
  EXTERNAL handshakes, `vsr_io_run` (a refused submission offered again,
  the `refused` hook), a small ring, stream timers, redial,
  a view change, replicated flushes, and purity (`tests/lib/pure_executor`
  around every primitive).
- `tests/integration/engine`: real engines, cores and stores on simulated
  nodes. It covers attach modes, a group's life cycle, the client limit, close
  ordering, the minimum pool, a stream of commits received with the
  pool at the rule's minimum, a lagging peer's hot LOG result kept in the
  log cache while the tail ring wraps, full node queues, a learner down, a
  backup down for several batches of commits, write errors and two groups on
  one set of engines, each checked against the cluster's history.

## Known limits

- The file-slot minimum is below what a replica can hold, and a log that
  finds no slot keeps its store waiting (open/engine-file-slots-undercounted).
- A failed slot clear leaves its file registered
  (open/engine-failed-slot-clear).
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
- A close that finds a requester's stream still dialing never finishes
  (open/stream-close-while-dialing).
- A replica can reach STOPPED with caller events still queued, and detach
  drops their leases without a RELEASE
  (open/engine-stopped-queued-events).
- No test reaches the skip after a blocked MESSAGE
  (open/test-engine-input-blocked-skip).
- No public atomic-publish helper (open/engine-atomic-publish-helper), and
  no tuning for the motivating SQLite application
  (open/engine-sqlite-tuning).
