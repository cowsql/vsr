# The engine's tables

Covers: nothing; [engine.md](engine.md) covers the engine's files and links this doc.
Contract: `include/vsr-io.h`
Tests: `tests/unit/pool.c`, `tests/unit/slots.c`, `tests/unit/deadline.c`

## Purpose

The engine owns three tables that the link, stream, store and snapshot
modules plan against: the payload pool of slabs (`pool.c`), the slot table
that turns a record's `user_data` into its owner (`slots.c`) and the
deadline set that replaces every kernel timer (`deadline.c`). This doc
holds how each works; [engine.md](engine.md) holds the engine that owns
them.

## Invariants

[engine.md](engine.md)'s invariants 6 and 7 (slab accounting, the
provision floor) are the pool's, 8 (live slots) the slot table's and 10
(deadline order) the deadline set's.

## How it works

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

## Edges

- **The engine** ([engine.md](engine.md)) turns the pool's decisions into
  `PROVIDE` records, allocates a slot for each record it prepares and
  dispatches each completion through it, and pops the due deadlines at
  each poll to their owners.
- **The modules** ([link.md](link.md), [stream.md](stream.md),
  [store.md](store.md), [snapshot.md](snapshot.md)) hold slabs, take slots
  for their records and arm their own deadlines.

## Failure handling

- A full slot table makes prepare stop; a completion with no live slot is
  dropped and counted in the slot table.
- A caller acquire past its share fails `ELIMIT`, and a release of a slab
  the caller does not hold `EINVAL`.
- A receive that ends `-ENOBUFS` marks the pool starved until the ring
  holds a buffer again.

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

## Known limits

- The reserve does not cover slabs held past their purpose
  (open/engine-pool-reserve-held-slabs).
