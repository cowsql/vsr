# Store

Covers: `src/io/store.c`, `src/io/store.h`
Contract: `include/vsr-io.h`; `docs/vsr-api.md` "Indexed storage"
Tests: `tests/unit/store.c`, `tests/integration/uring_faults.c`, `tests/fuzzy/recovery.c`

The on-disk format (superblocks, segment headers, records, clients files),
recovery of an existing log and the freeing of segment slots are in
[store-format.md](store-format.md). This doc covers what the store does
with a log while it runs: packing, the tail ring, writes and flushes, the
indexes and the loads.

## Purpose

The store is the indexed log of one replica. It implements the core's
storage contract (`docs/vsr-api.md` "Indexed storage") over one
preallocated file per group, plus the clients files the snapshot module
writes (decisions/files-only-store).

It is a sans-IO planner, like the rest of the I/O layer:

- It consumes the core's LOAD, STORE, SYNC and RECLAIM ops as the engine
  routes them, and queues one completion per op for the engine to turn into
  a COMPLETE event.
- It packs records into the tail ring and keeps every index. It plans file
  operations, writes, flushes and reads as executor records through
  `vsr_io_store_prepare`, and consumes their results in
  `vsr_io_store_complete`.
- It never calls the executor and never allocates. Its bookkeeping lives in
  the replica's metadata region and its ring in the replica's tail region,
  both sized by `vsr_io_store_size`.

## Invariants

1. **A STORE completes when its record is packed and indexed**, before its
   write is issued. Only a SYNC waits for the disk
   (decisions/store-completes-before-write).
2. **STOREs apply in sequence order.** Each STORE must carry the sequence
   after the newest one accepted, and a held STORE holds every STORE after
   it. A LOAD is resolved against the indexes when it is accepted, never
   behind a held STORE (decisions/one-client-record-version).
3. **Every op accepted gets exactly one completion.** Completions queue in
   a ring of `3 * operations` that never fills.
4. **The ring mirrors the file.** Over every live extent the ring holds the
   file's bytes exactly, so writes go straight from the ring and a hot
   result points into it (decisions/tail-ring). An extent of a freed slot
   is dead and answers for nothing.
5. **No pinned or unwritten byte is overwritten.** A STORE whose packing
   would reach past the pinned floor plus the ring's size is held.
6. **Every hold ends.** `vsr_io_store_check` enforces the ring rule
   (decisions/tail-ring). A STORE that needs a slot nothing can free fails
   instead of waiting.
7. **A written block is never rewritten**
   (decisions/blocks-never-rewritten). Every write starts at a block
   boundary and covers whole blocks, the last one padded. A write is never
   split or resubmitted, and is at most 1 GiB
   (decisions/no-split-writes).
8. **A record never crosses a segment boundary or a ring wrap.** The
   records of a segment are written only once its header's write
   completed.
9. **The acknowledged prefix is contiguous.** `written` advances over the
   completed writes in issue order only, and a SYNC of sequence `s`
   completes only once `s` is on media.
10. **The op ring holds the current version of every op in
    `[retained_begin, log_end)`.** The versions table holds every version
    a TRUNCATE removed, until the applied RECLAIM passes it.
11. **The client table holds at most `max_clients` entries**, in-flight
    ones included (decisions/admission-in-flight-flag). A client's
    completed record never moves back to a lower request number.
12. **A load whose answer a later change rewrote completes `RETRY`**,
    never with another revision's answer.
13. **A non-OK STORE completion fences the store.** From then on every op
    completes `FAILED`.

## How it works

### Sizes and checks

`vsr_io_store_check` runs at attach (`src/io/replica.c`). It returns
`EINVAL` for a malformed value and `ELIMIT` for a capacity rule:

- `block_bytes` is a power of two of at least 512, and `segment_bytes`
  and `cache_bytes` are nonzero multiples of it;
- `segments >= 2`, `max_segments >= segments`, `max_entries >=
  batch_entries`, `max_clients >= 1` and `inflight_writes >= 1`;
- the record limit (`vsr_io_codec_record_limit`,
  decisions/max-record-bytes) fits one slab less two blocks, and one
  segment after its header;
- `segment_bytes + 2 * block_bytes` and the largest write,
  `write_behind_bytes + max_record_bytes + block_bytes`, fit the
  executor's lengths (decisions/no-split-writes);
- the ring rule (decisions/tail-ring):

  ```text
  cache_bytes >= write_behind_bytes + pinned_payload_bytes
                 + 2 * max_record_bytes + 2 * header_bytes + block_bytes
  ```

The replica also bounds `inflight_writes` by
`VSR_IO_ENGINE_INFLIGHT_WRITES_MAX`.

`header_bytes` is the segment header's limit rounded up to a block. The
metadata region holds, in this order:

- the segment table (`max_segments`) and the extent FIFO;
- the write ring (`inflight_writes`);
- the op ring and the versions table (`max_entries` each);
- the client table;
- the held STORE, SYNC and LOAD queues (`operations` each) and the load
  references (`operations * batch_entries`);
- the ring pins (one per decode region) and the completion ring;
- the copies of the logical state, and the log path.

The tail region is the ring (`cache_bytes`) followed by the two
superblock blocks. It is registered with the executor as one fixed
buffer.

The extent FIFO holds `cache_bytes / (segment_bytes - max_record_bytes) +
4` extents: one per segment start the ring can hold, plus the wrap and the
partial first one. The client table has a power of two of at least `2 *
max_clients` buckets.

### Options

The store applies no defaults: it uses every option as given.

| Option | Meaning |
| --- | --- |
| `block_bytes` | Alignment of every write and read |
| `segments`, `max_segments` | Slots allocated at creation; the bound the file grows to |
| `segment_bytes` | Slot size: space against reclamation granularity |
| `direct_io` | 1: the log is opened `O_DIRECT` |
| `sync_mode` | `VSR_IO_SYNC_DSYNC` (0): writes carry `O_DSYNC`; `VSR_IO_SYNC_FDATASYNC`: plain writes and a separate flush |
| `sync_delay_ns` | FDATASYNC: how long the first SYNC of a batch holds its flush |
| `flush_interval_ns` | The replicated write-behind cadence and the idle superblock delay; 0 means 100 ms |
| `write_behind_bytes` | Unwritten bytes at which STOREs are held |
| `cache_bytes` | The tail ring; at least the ring rule |
| `max_entries`, `max_clients` | Index capacities |
| `inflight_writes` | Record writes in flight at once |
| `on_write_error` | `VSR_IO_WRITE_ERROR_FENCE` (0) or `VSR_IO_WRITE_ERROR_CONTINUE` |

### Life cycle

The engine opens the store when the core issues its RECOVERY LOAD
(`vsr_io_store_open`, from `src/io/loop.c`). The states are:

- `OPENING`: an OPENAT of `<path>/log` into a registered file slot. An
  existing log goes to `RECOVERING`, a missing one (`ENOENT`) to
  `CREATING`. Any other error, or a path too long, fences.
- `CREATING`: one FALLOCATE per slot up to `segments` (the first one also
  covers the superblocks), then both superblocks in one write with a
  random nonzero generation, then the first segment's header through the
  write planner. In FDATASYNC mode a flush follows the header. The store
  is then `READY`, and a NEW or JOIN's RECOVERY load completes
  `NOT_FOUND`. A RECOVER of a missing log completes `NOT_FOUND` at once
  and creates the log behind it (decisions/recover-missing-log).
- `RECOVERING`: recovery of an existing log, under every start mode
  ([store-format.md](store-format.md) "Recovery"). It ends `READY` or
  fenced.
- `READY`: serving.
- `FAILED`: fenced.

STOREs and SYNCs are accepted while `CREATING` and wait until the store
is `READY`. LOADs are answered at once. RECLAIM needs `READY`.

`vsr_io_store_close` returns `EBUSY` while a write, a flush, a superblock
write, a file operation, a cold read or a recovery read is in flight.
Otherwise it forgets the file slot and marks the store `CLOSED`.

### Packing

`vsr_io_store_store` checks the op. It returns `EINVAL` for a STORE out
of sequence, a full queue, or a state other than `CREATING` or `READY`.
It sizes the record (`vsr_io_codec_record_bytes`) and queues it. A record
over the limit, impossible for a core within its limits, fails `FAILED`
and fences.

The queue then drains from its head while the store is `READY`. A STORE
is held at the first of these checks that fails:

1. **Base file.** A RESTORE, or a PUBLISH of a snapshot that is neither
   the latest capture nor the current base, waits for its clients file.
   It does so only when the replica's role after the transaction is FULL
   (decisions/base-files).
2. **Segment fit.** The record, with the pad that closes the ring's last
   block before a wrap, may not fit the current segment. The segment is
   then sealed, and the store looks for a slot in this order:
   - a free one;
   - one `vsr_io_store_free_segments` frees;
   - in memory-only mode, one more slot of the table;
   - a growth (one FALLOCATE, then the superblock naming the slot), while
     the file has fewer than `max_segments` slots.

   Without a slot the STORE is held. Nothing can free when no growth is
   possible, no slot is `FREEING` or `FLUSHING`, and no RECLAIM or base
   term waits for the media. The STORE then fails `FAILED`
   (decisions/freeing-floor).
3. **Pinned floor.** The whole packing is simulated without touching the
   ring (`pack_end`):
   - the seal's pad;
   - the next header, at a block boundary, after a possible wrap;
   - the record, after a possible wrap;
   - its trailing pad.

   The STORE is held if the end passes `pin_floor + cache_bytes`.
   `pin_floor` is the lowest of every lease pin's begin and the start of
   the oldest write not complete. That start is `issued` when no write is
   out, and `head` in memory-only mode.
4. **Write-behind.** The STORE is held while `head` minus that written
   floor exceeds `write_behind_bytes`. The check comes before the record
   is packed, so unwritten bytes stay below `write_behind_bytes` plus one
   record and its pad.

Only then does the store seal and open a segment, wrap, and copy the
record (`vsr_io_codec_put_record`). The record carries the generation,
the run and `durable`, the sequence acknowledged to the core so far. The
store indexes it from the ring copy and completes the STORE `OK`.

Held STOREs are tried again at every poll and whenever a write, flush,
superblock or read completes. They are also tried after a RECLAIM, a
capture's end, a base set and a base resume.

### The tail ring

The ring is addressed by unwrapped offsets: `head` grows for ever, and
the byte lies at `head % cache_bytes`. `file_head` is the file offset of
the same byte. An extent maps a ring range to a file range. It never
crosses a segment boundary or a wrap, so both ranges are contiguous.

- Opening a segment pads to a block, and wraps when the header doesn't
  fit. It starts an extent at the slot's first byte, with the header in
  it. The slot is `HEADER` until that write completes, then `OPEN`.
- Sealing pads to a block and marks the slot `SEALED` with its last
  sequence.
- A wrap pads to a block, closes the current write, and moves `head` to
  the next ring start. The skipped ring bytes are not mirrored, and the
  file continues at the padded offset in a new extent.
- A `head` exactly at the ring's end starts a new extent too. So no
  extent, and no write, runs past the ring into the superblock blocks.
- Packing over old bytes trims the oldest extent and drops the ones it
  passes.

`vsr_io_store_hot` finds a live extent that holds a whole file range and
returns a piece of the ring. A record is never split, so it is one piece.
`vsr_io_store_pin` pins the range under a lease index, and
`vsr_io_store_release` unpins it at the lease's RELEASE.

### Writes

`vsr_io_store_prepare` plans at most one record write per call per
replica, and only while an entry of the write ring (`inflight_writes`)
and an executor slot are free:

- the write starts at `issued`, in the first live extent with bytes
  there, and is cut at that extent's end; a wrap's gap moves `issued`
  over it;
- a segment header is a write of its own, and the records after it wait
  for its completion;
- the newest extent is padded to a block in the ring first, so the ring
  and the file agree;
- each write is `WRITE | FIXED_FILE | FIXED_BUFFER` from the ring, at the
  extent's file offset; `issued` moves to its end, and the next write
  starts there.

A write completes whole or is an error. Writes may complete out of order.
`written` advances to the last sequence of the contiguous completed
prefix, in issue order.

Superblock writes use the two blocks after the ring. They alternate
between copies A and B and are never concurrent. A superblock is written
after IDENTITY, after a growth, after freeing changes the start segment,
and as the idle write below. It carries `durable` as its floor.

### SYNC and flushes

`durable_now` is `written` in DSYNC mode and `flushed` in FDATASYNC mode.
A SYNC of `s` completes once `durable_now >= s`. SYNCs complete in their
order, and `durable` becomes the largest sequence acknowledged.

- **DSYNC.** The log is opened `O_DSYNC`, so a write is on media at its
  completion. No flush is issued.
- **FDATASYNC.** A SYNC raises `flush_target` and asks for a flush. Poll
  makes it due at once, or `sync_delay_ns` after the first SYNC of a
  batch. A due flush (`FSYNC | DATASYNC`) is issued once `written >=
  flush_target`. Its completion sets `flushed` to the `written` of its
  issue. A SYNC left over asks for the next flush.
- **The store's own flush** (`flush_request`, FDATASYNC only) is issued as
  soon as none is out, without waiting for `flush_target`. It is asked
  for:
  - by creation, after the first header;
  - by freeing, after a superblock write;
  - by a completed superblock write that raised the floor;
  - by a STORE held for a slot, while a RECLAIM or base term waits for
    the media.
- **Replicated write-behind.** The core issues no SYNC in
  `VSR_REPLICATED` (`src/protocol.c`). In FDATASYNC mode the store
  flushes `flush_interval_ns` after a write leaves `written > flushed`.
  In DSYNC mode every write is already on media.
- **Idle floor** (decisions/durable-floor). When `durable` passes the
  floor of the newest superblock and no record was packed since, poll
  arms `flush_interval_ns`. If still no record was packed when it
  expires, a superblock write carries the new floor. A record packed
  meanwhile carries it in its `flushed` field instead.

In durable mode the sync delay is armed on the replica's SYNC deadline
handle and the idle write on its FLUSH handle. In replicated mode the
write-behind interval is armed on the FLUSH handle.
`vsr_io_store_deadline` reports the earlier of the two.

### Indexes

`index_apply` applies a record from its bytes: the ring copy of a STORE,
or a recovery chunk (decisions/index-apply). It checks every change
descriptor against the record's length first, then applies each change:

| Change | Effect |
| --- | --- |
| APPEND | Each entry must be the next op at `log_end`. Its op ring slot takes the version; a slot holding another op means an unreclaimed revision still names it: `FAILED`. A client's entry links `previous` to the client's retained op, becomes the retained op, and clears the in-flight flag. The client entry is created when absent. |
| TRUNCATE | `first` below `log_begin` is `CORRUPT`. From `log_end - 1` down to `first`, each version moves to the versions table with `truncated` set to the sequence (table full: `FAILED`) and leaves the ring. A client whose retained op it was falls back to `previous` when that op is still current and at or above `log_begin`, else to none. |
| CLIENTS | Per record: a zero id or number is `CORRUPT`. A greater number replaces the client's record and clears the in-flight flag; an equal number with another op is `CORRUPT`; a lower number is ignored. |
| HARD_STATE | Decoded into the hard-state copy. |
| PUBLISH | The anchor is replaced, its manifest copied out of the ring. The latest capture becomes the base through the capture's offsets, and a loaded base file through its own. Any other snapshot than the current base becomes the base at this sequence, the entries' offsets unchanged: a witness keeps no records, and recovery loads the file after its scan. |
| RESTORE | The anchor is replaced. `log_begin` becomes `op + 1`, recorded in the trim history, and `log_end` is raised to at least that; the ring keeps the older ops for older revisions. With its loaded file, the table keeps only the entries the file's records cover; otherwise it is emptied. The retained ops are then rebuilt over `[log_begin, log_end)`, which creates an entry for each client that has one. |
| TRIM | Clamped to `log_end`. Clients whose retained op it passes lose it; `log_begin` moves, and the trim history records it. |
| IDENTITY | Only once, in sequence 1. The superblock is rewritten to carry it. |

A change that contradicts the log is `CORRUPT`, and an index at capacity
is `FAILED`. The empty log takes its bounds from the first APPEND, TRIM
or RESTORE. TRUNCATE, TRIM and RESTORE set `reindexed`, and RESTORE sets
`restored`. An entry left with no record, no retained op and no in-flight
flag is deleted.

The indexes are fixed arrays:

- **Op ring**: `ops[op % max_entries]` holds the current version of every
  op in `[retained_begin, log_end)`: its record's sequence, offset and
  length, the change and entry index in it, the client and `previous`.
- **Versions**: `max_entries` rows of `(op, appended, truncated)` and the
  location, valid at the revisions in `[appended, truncated)`.
- **Trim history**: the last 64 `(sequence, log_begin)` events of TRIM and
  RESTORE. RECLAIM reads `retained_begin` from it
  (decisions/retained-begin).
- **Client table**: open addressing with linear probing and backward-shift
  deletion, so no tombstone accumulates. Each entry holds:
  - the completed record's location;
  - the retained op;
  - the record's offset in the current base file;
  - the offsets of the latest capture and of the file being loaded;
  - the in-flight flag.

**RECLAIM** of `oldest` returns `EINVAL` above `readable + 1`. It raises
`reclaim` and completes `OK` at once. It applies only as far as the
sequence on media (`reclaimed`, decisions/freeing-floor):

- `retained_begin` moves to `log_begin` as of that revision, and the op
  ring is cleared below it;
- versions truncated at or below it are dropped;
- slots are freed ([store-format.md](store-format.md) "Freeing").

### Loads

`vsr_io_store_load` returns `EINVAL` for:

- a sequence above `readable` or below `reclaim`;
- a RECOVERY type (only `vsr_io_store_open` answers it);
- a zero `max_count`, or a LOG with `first > end` or `max_count >
  batch_entries`;
- a full queue.

It then resolves the records the load needs into `load_refs`:

- **LOG**: from `first`, while `op < end` and the count allows. It takes
  the current version when its sequence is at or below the load's, else
  the version valid at it, else it stops. Nothing found for a nonempty
  range is `NOT_FOUND`.
- **CLIENT**: no entry or no record is an empty result. It is `RETRY`
  when the record is newer than the load's sequence, or a RESTORE came
  after it. The record is read from the ring when still there. Else it is
  read from the base file when the base holds it. Else it is read from
  the log while its slot still holds its segment (`record_live`). Else it
  is `CORRUPT`.
- **REQUEST**: no entry or no retained op is an empty result. It is
  `RETRY` when `reindexed` is after the load's sequence. Otherwise it
  takes the retained op, walking `previous` while the version is newer
  than the load.

A load whose records are all in the ring is built at once when a lease
is free (`vsr_io_lease_alloc`). The result is a `vsr_loaded` graph in the
lease's region, with spans into the ring and one pin from the lowest
record to the highest. Every other load waits in a FIFO queue.

When the queue's head is cold, it is read with one `READ | FIXED_FILE |
FIXED_BUFFER` into a pool slab (decisions/max-record-bytes):

- each replica has at most one cold read in flight, of the block-aligned
  range covering its records;
- the batch is cut where the range would pass the slab, leave the
  segment, or reach a record whose write has not completed, and a read
  whose first record is unwritten waits for that write;
- a base-file read takes a whole slab from the record's block, through
  `base_slot`; it is resolved again when issued, since a PUBLISH or
  RESTORE packed meanwhile may have moved the record;
- on completion each record's header, sequence and CRCs are checked, and
  the entries are decoded with spans into the slab, whose reference the
  lease takes.

A LOG result stops before the entry that would pass `max_bytes`, never
before the first, and `next = first + count`. Every `OK` completion, an
empty one included, names the lease that holds the graph.

### Clients, captures and base files

- **Admission.** `vsr_io_store_admit` is true for a known incarnation. For
  an unknown one it is true while the table holds fewer than
  `max_clients` entries, and it inserts the entry with the in-flight flag
  set. `vsr_io_store_replied` clears the flag and deletes an entry left
  with nothing. The engine calls admit from `vsr_io_submit` and replied
  for every non-OK REPLY (decisions/max-clients-admission).
- **Capture.** `vsr_io_store_snapshot_clients` lists every completed
  record, as the log's or, when its slot was freed under the base, as the
  base file's (sequence 0, the base offset). It resets the capture
  offsets and sets `capture_floor` to the oldest log record listed.
  `capture_offset` records each client's offset in the new file.
  `capture_end` makes the file the latest capture and lifts the floor; a
  zero id only abandons the capture.
- **Base file.** `base_wanted` reports the file a held transaction waits
  for. The snapshot module loads it with `base_begin`, one `base_record`
  per file record and `base_end`, then calls `base_resume`.
  `base_record` merges by request number:
  - a greater number replaces the entry's record with a file-only one
    (sequence 0, the file offset);
  - an equal number must name the same op, else `EINVAL`;
  - a lower number is ignored;
  - a full table is `ELIMIT`.

  Applying a base points each entry at its file offset, and sets
  `client_base` to the sequence, lowered below the record of any entry the
  file doesn't cover (decisions/base-files).

## Edges

- **Engine** (`src/io/loop.c`):
  - routes every LOAD of a core update before its STOREs, then SYNC and
    RECLAIM;
  - completes an op `FAILED` when the store refuses it with `EINVAL`;
  - drains `vsr_io_store_next_completion` into COMPLETE events;
  - polls the store each iteration, and calls `prepare` and `complete`
    with the executor's records.

  It owns the leases and the pool the loads use, and admission at
  `vsr_io_submit`.
- **Replica** (`src/io/replica.c`): `check`, `size` and `init` at attach,
  `close` at detach, and `status`.
- **Snapshot module** (`src/io/snapshot.c`):
  - captures through `snapshot_clients`, `vsr_io_store_hot` and the
    capture calls;
  - loads base files through the base calls;
  - keeps `base_slot` on the current base file
    (decisions/snapshot-base-slot).
- **Codec** (`src/io/codec.c`): encodes and decodes records, segment
  headers, superblocks and client records, and gives the record limit.
- **Core**: the storage contract in `docs/vsr-api.md`. The core names its
  stored sequence in CLIENT and REQUEST loads, and reloads on `RETRY`.

## Failure handling

- **Malformed op**: `EINVAL`, a caller bug. The engine completes it
  `FAILED`.
- **Fence** (`store_fail`): the store is `FAILED`.
  - The RECOVERY load, if still open, completes with the fence's status.
  - Every held STORE, SYNC and LOAD completes `FAILED`, and so does every
    later op.
  - A cold read in flight keeps its slab until its completion releases it.
- **A failed STORE**: `CORRUPT` for bytes or a change the log
  contradicts, `FAILED` for a full index or table or a slot nothing can
  free. The store fences, since a non-OK STORE fences the replica
  (`vsr.h`).
- **Write errors**: a negative or short record write, a negative
  superblock write, or a failed flush (decisions/no-split-writes).
  - Under FENCE, or while the log is being created, the store fences.
  - Under CONTINUE the store goes memory-only. No write, flush, growth or
    superblock is issued again, and new slots come from the table without
    FALLOCATE. `FREEING` and `FLUSHING` slots become free, and the floor
    terms that waited for the media apply. Every queued SYNC, and every
    later one not already satisfied, completes `FAILED`.
  - The store doesn't check the durability mode under CONTINUE. In
    durable mode the next SYNC fails, which fences the replica.
- **Load errors**: a cold read's negative result is `FAILED`. A short
  read that leaves a record incomplete, or a header, sequence or CRC that
  doesn't match, is `CORRUPT`. Neither fences the store.
- **Base load**: `base_resume` with a non-OK status fails the held
  transaction with that status and fences.

## Tests

- `tests/unit/store.c` drives one store over a fake executor and an
  in-memory disk. The disk checks alignment and registered regions,
  asserts that no block is written twice, and can tear and lose writes.
  The cases cover:
  - the checks, creation, packing and the holds (write-behind, pins,
    slots);
  - the wrap and seal edges, SYNC in both modes, the sync delay, growth,
    the idle superblock and replicated flushing;
  - write errors under both policies;
  - every change type, the index limits, hot and cold loads and `RETRY`;
  - captures, base files, freeing, and recovery.

  A seeded random walk (`test_walk`) of STOREs, SYNCs, RECLAIMs, LOADs,
  captures and crashes (torn writes, lost blocks, flipped bytes) checks
  each recovery against an independent reading of the image, and reads
  the model's log and client records back.
- `tests/fuzzy/recovery.c` runs that walk from libFuzzer input instead of
  a seed.
- `tests/integration/uring_faults.c` fails a backup's record writes over
  real rings under CONTINUE. It checks that the group still commits and
  that the replica recovers.

## Known limits

- A short superblock write counts as complete
  (open/store-short-superblock-write).
- A base file's records change the client table before the held
  transaction packs (open/store-base-merge-before-pack).
- After a write error under CONTINUE, `written` stops advancing
  (open/store-continue-written-stops).
- A CLIENTS record with an equal number is checked by its op only
  (open/store-client-equal-number-op-only).
- A hot LOG batch pins the ring from its lowest record to its highest
  (open/store-hot-log-batch-pin-range).
- A SYNC's flush waits for the latest SYNC's target
  (open/store-sync-waits-for-latest-target).
- A RECLAIM far ahead of the SYNCs flushes at the pace of slot exhaustion
  (open/store-reclaim-flush-cadence).
- `vsr_io_store_status.durable` counts SYNCs only
  (open/store-status-durable-replicated).
- The versions table is sized like the op ring
  (open/store-versions-sized-like-op-ring).
- A PUBLISH of the latest capture relies on no capture overlapping it
  (open/store-publish-capture-offsets).
- The store runs only on a file (open/store-block-devices). Its I/O
  completes through interrupts, never IOPOLL (open/uring-store-iopoll).
- The client table grows with every incarnation ever seen, bounded only
  by `max_clients` (open/core-retire-client-incarnation).
