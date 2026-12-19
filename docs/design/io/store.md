# Store

Covers: `src/io/store.c`, `src/io/store.h`
Contract: `include/vsr-io.h`; `docs/vsr-api.md` "Indexed storage"
Tests: `tests/unit/store.c`, `tests/integration/crash_points.c`, `tests/integration/full_disk.c`, `tests/integration/uring_faults.c`, `tests/fuzzy/recovery.c`

The on-disk format (superblocks, segment headers, records, clients files),
recovery of an existing log and the freeing of segment slots are in
[store-format.md](store-format.md). [store-open.md](store-open.md) says
what a start does with the files it finds, and [store-room.md](store-room.md)
how many entries and clients the store still takes. This doc covers what the store does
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
   a ring of `3 * operations` that never fills. An op the store refuses
   with `EINVAL` gets none from the store: the engine completes it.
4. **The ring mirrors the file.** Over every live extent the ring holds the
   file's bytes exactly, so writes go straight from the ring and a hot
   result is copied from it (decisions/tail-ring,
   decisions/hot-load-copies). An extent of a freed slot is dead and
   answers for nothing.
5. **No byte is overwritten before it is on media.** A STORE whose packing
   would reach past the media floor plus the ring's size is held. In
   FDATASYNC mode a written byte no flush covered is not on media
   (decisions/failed-flush-writes-again).
6. **Every hold ends once the disk works.** `vsr_io_store_check` enforces
   the ring rule (decisions/tail-ring). A STORE that needs a slot waits only
   while something under way can free one, and fails otherwise
   (`slot_coming`, "Packing"). A hold for rows of the versions table ends at
   a RECLAIM (decisions/truncate-waits-for-versions).
7. **A written block never gets other bytes**
   (decisions/blocks-never-rewritten). Every write starts at a block
   boundary and covers whole blocks, the last one padded. A write goes out
   again only after a failure, whole and with the same bytes. It is at most
   1 GiB (decisions/no-split-writes).
8. **A record never crosses a segment boundary or a ring wrap.** The
   records of a segment are written only once its header's write
   completed.
9. **The acknowledged prefix is contiguous.** `written` advances over the
   completed writes in issue order only, and a SYNC of sequence `s`
   completes only once `s` is on media.
10. **The op ring holds the current version of every op in
    `[retained_begin, log_end)` that has one.** The ops a RESTORE skips
    have none. The versions table holds every version a TRUNCATE removed
    or an APPEND of held entries replaced,
    until the applied RECLAIM passes it. A recovered store starts with
    `retained_begin` at `log_begin` and no version.
11. **What the log brings has a place in the client table**, which takes
    two histories of `max_clients` (decisions/core-admits-clients). Completed
    records are at most `max_clients`. A client's completed record never moves
    back to a lower request number.
12. **A CLIENT or REQUEST load whose answer a later change rewrote
    completes `RETRY`**, never with another revision's answer, except as
    open/store-load-answers-another-revision says. A LOG load reads the
    versions valid at its sequence instead.
13. **A non-OK STORE completion fences the store.** From then on every op
    completes `FAILED`.
14. **A `READY` store has its log's name on media.** A `log` appears in the
    directory only whole and flushed, and every open fsyncs the directory
    before `READY` (decisions/log-created-aside).

## How it works

### Sizes and checks

`vsr_io_store_check` runs at attach (`src/io/replica.c`). It returns
`EINVAL` for a malformed value:

- `block_bytes` not a power of two of at least 512, or `segment_bytes` or
  `cache_bytes` not a nonzero multiple of it;
- a zero `segments`, `max_segments`, `max_entries`, `max_clients` or
  `inflight_writes`;
- `direct_io` above 1, a `sync_mode` out of range, a
  `sync_delay_ns` or `flush_interval_ns` of `VSR_NO_DEADLINE` or more, or
  a nonzero `reserved` byte.

It returns `ELIMIT` when a capacity rule fails:

- `segments >= 2`, `max_segments >= segments` and `max_entries >=
  batch_entries`;
- the record limit (`vsr_io_codec_record_limit`,
  decisions/max-record-bytes) fits one slab less two blocks, and one
  segment after its header;
- `segment_bytes + 2 * block_bytes` fits the executor's 32-bit lengths,
  and the largest write, `write_behind_bytes + max_record_bytes +
  block_bytes`, is at most 1 GiB (decisions/no-split-writes);
- the ring rule (decisions/tail-ring):

  ```text
  cache_bytes >= write_behind_bytes + 2 * max_record_bytes
                 + 2 * header_bytes + block_bytes
  ```

- the slots that a checkpoint can free hold an entry and what is kept back
  ([store-room.md](store-room.md) "The smallest log").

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
- the completion ring;
- the copies of the logical state, and the paths of `log` and `log.tmp`
  (4096 bytes each). The copies are one `vsr_shape_epoch` for the hard
  state, then a `vsr_shape_checkpoint` for the anchor and `manifest_bytes`
  for the manifest copied out of the log record; the record's spare spans
  cover the anchor's second span and its padding.

The tail region is the ring (`cache_bytes`) followed by the two
superblock blocks, aligned to the block or 4 KiB, whichever is larger. It
is registered with the executor as one fixed buffer.

The extent FIFO holds `cache_bytes / (segment_bytes - max_record_bytes) +
4` extents: one per segment start the ring can hold, plus the wrap and the
partial first one. The client table has a power of two above `2 *
max_clients` buckets, so a search always finds an empty one.

### Options

The store uses every option as given, except a zero `flush_interval_ns`,
which means 100 ms.

| Option | Meaning |
| --- | --- |
| `block_bytes` | Alignment of every write and read |
| `segments`, `max_segments` | Slots allocated at creation; the bound the file grows to |
| `segment_bytes` | Slot size: space against reclamation granularity |
| `direct_io` | 1: the log is opened `O_DIRECT` |
| `sync_mode` | `VSR_IO_SYNC_DSYNC` (0): writes carry `O_DSYNC`; `VSR_IO_SYNC_FDATASYNC`: plain writes and a separate flush |
| `sync_delay_ns` | FDATASYNC: how long the first SYNC of a batch holds its flush |
| `flush_interval_ns` | The replicated write-behind cadence and the idle superblock delay; 0 means 100 ms |
| `write_behind_bytes` | Unwritten bytes above which STOREs are held |
| `cache_bytes` | The tail ring; at least the ring rule |
| `max_entries`, `max_clients` | Rows of the op ring; clients the group may have |
| `inflight_writes` | Record writes in flight at once |

### Life cycle

The engine opens the store when the core issues its RECOVERY LOAD
(`vsr_io_store_open`, from `src/io/loop.c`). The store ignores an open
unless it is `CLOSED`, and the engine completes a second RECOVERY LOAD
`FAILED` itself. The states are:

- `OPENING`: an OPENAT of the directory, then one of `<path>/log`, each
  into a registered file slot. The directory's (`dir_slot`) stays open
  until the detach. An existing log goes to `RECOVERING`, a missing one
  (`ENOENT`) to `SETTING_ASIDE` under RECOVER and to `RECOVERING` under NEW
  and JOIN, which list the directory there first. Any other error, or a
  path too long, fences.
- `CREATING`: the log is made as `<path>/log.tmp`
  ([store-format.md](store-format.md) "Recovery", "Creation"), its first
  segment's header through the write planner, and renamed to `log`. The
  store is then `READY`, and a NEW or JOIN's RECOVERY load completes
  `NOT_FOUND`. A RECOVER without a log, or whose damaged log was set aside,
  completes `NOT_FOUND` first and creates the log behind it
  (decisions/recover-missing-log).
- `RECOVERING`: recovery of an existing log, under every start mode
  ([store-format.md](store-format.md) "Recovery"). It lists the directory,
  for what refuses a NEW or JOIN and for the strays of a RECOVER
  ([store-open.md](store-open.md) "Strays"), and fsyncs it. It ends `READY`,
  fenced, in `CREATING` for a NEW or JOIN without a log, or, for a damaged
  log under RECOVER, in `SETTING_ASIDE`.
- `SETTING_ASIDE`: the directory is listed, what is left of a log renamed
  ([store-open.md](store-open.md) "Setting a log aside"), and the RECOVERY
  load completed. It goes to `CREATING`.
- `READY`: serving.
- `FAILED`: fenced.

A shortage ends none of them before `READY`: the store waits and tries again
([store-open.md](store-open.md) "Shortages and errors").

STOREs and SYNCs are accepted while `CREATING` and wait until the store
is `READY`. LOADs are answered at once. RECLAIM needs `READY`. In
`CLOSED`, `OPENING`, `RECOVERING` and `SETTING_ASIDE` every op is `EINVAL`. In `FAILED`
every op completes `FAILED` at once.

`vsr_io_store_close` returns `EBUSY` while a write, a flush, a superblock
write, a file operation, a cold read or a recovery read is in flight.
Otherwise it releases a recovery slab, forgets the two file slots, which
the detach clears, and marks the store `CLOSED`. It drops queued ops
without a completion: detach closes the store only once none is queued.

### Packing

`vsr_io_store_store` checks the op. It returns `EINVAL` for a zero op or
transaction, a STORE out of sequence, a full queue, a state other than
`CREATING` or `READY`, or a transaction the codec rejects. It sizes the
record (`vsr_io_codec_record_bytes`) and queues it. A record over the
limit, impossible for a core within its limits, fails `FAILED` and
fences.

The queue then drains from its head while the store is `READY`. A STORE
is held at the first of these checks that fails:

1. **Versions.** A TRUNCATE may remove more ops, or an APPEND of held
   entries replace more, than the versions table has free rows
   (decisions/truncate-waits-for-versions).
2. **Base file.** A RESTORE, or a PUBLISH of a snapshot that is neither
   the latest capture nor the current base, waits for its clients file.
   It does so only when the replica's role after the transaction is FULL
   (decisions/base-files).
3. **Segment fit.** The record, with the pad that closes the ring's last
   block before a wrap, may not fit the current segment. The segment is
   then sealed, and the store looks for a slot in this order:
   - a free one;
   - one `vsr_io_store_free_segments` frees;
   - a growth (one FALLOCATE, then the superblock naming the slot), while
     the file has fewer than `max_segments` slots.

   Without a slot the STORE is held while anything under way can free one
   with no later STORE (`slot_coming`, decisions/freeing-floor):
   - a growth, one that waits for the disk included;
   - a slot that is `FREEING` or `FLUSHING`;
   - a RECLAIM or base term that waits for the media;
   - a `SEALED` slot no revision needs, which a running capture, a queued
     load or its own unwritten bytes still keep.

   With none of them the STORE fails `FAILED`. A STORE held for a growth
   takes a slot that frees meanwhile, and a growth whose FALLOCATE is not
   out is then dropped.
4. **Media floor.** The whole packing is simulated without touching the
   ring (`pack_end`):
   - the seal's pad;
   - the next header, at a block boundary, after a possible wrap;
   - the record, after a possible wrap;
   - its trailing pad.

   The STORE is held if the end passes the media floor plus `cache_bytes`.
   The written floor is the start of the oldest write not complete, or
   `issued` when there is none. The media floor is the written floor in
   DSYNC mode. In FDATASYNC mode it is `flushed_floor`, the written floor at
   the issue of the last flush that succeeded. No lease moves either
   (decisions/hot-load-copies).
5. **Write-behind.** The STORE is held while `head` minus the written
   floor exceeds `write_behind_bytes`. The check comes before the record
   is packed, so unwritten bytes exceed `write_behind_bytes` by at most
   what one STORE packs: its record and pad and, at a seal, the seal's pad
   and the next segment's header (decisions/tail-ring).

Only then does the store seal and open a segment, wrap, and copy the
record (`vsr_io_codec_put_record`). The record carries the generation,
the run and `durable` ("SYNC and flushes"). The
store indexes it from the ring copy and completes the STORE `OK`.

What is kept back for a checkpoint keeps a STORE from finding no slot in normal
work ([store-room.md](store-room.md)).

Held STOREs are tried again at every poll and whenever any executor
record of the store completes. They are also tried after a RECLAIM, a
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
- A wrap pads to a block and moves `head` to the next ring start, where a
  new extent begins. The skipped ring bytes are not mirrored, and the file
  continues at the padded offset. When nothing was left to issue before
  the gap, `issued` moves over it.
- A `head` exactly at the ring's end starts a new extent too. So no
  extent, and no write, runs past the ring into the superblock blocks.
- Packing over old bytes trims the oldest extent and drops the ones it
  passes.

`vsr_io_store_hot` finds a live extent that holds a whole file range and
returns a piece of the ring. A record is never split, so it is one piece.
Hot loads and the snapshot module's captures copy records through it, at
once, since the next STORE may pack over the piece.

### Writes

`vsr_io_store_prepare` issues, in this order while the executor has room:
a growth FALLOCATE or a superblock write, at most one record write per
call per replica, a flush, then a cold read. A record write needs an
entry of the write ring (`inflight_writes`) and an executor slot:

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

A write completes whole or failed. Writes may complete out of order.
`written` advances to the last sequence of the contiguous completed
prefix, in issue order.

Superblock writes use the two blocks after the ring. Creation writes both
copies in one write. After that they alternate between copies A and B and
are never concurrent. A superblock is written after IDENTITY, after a
growth, after freeing frees a slot (and names the new start segment), as
the idle write below, and once by recovery. It carries `durable` as its
floor.

### SYNC and flushes

`vsr_io_store_sync` returns `EINVAL` for a zero op or sequence, a
sequence beyond the newest STORE accepted, a full queue, or a state other
than `CREATING` or `READY`.

`durable_now` is `written` in DSYNC mode and `flushed` in FDATASYNC mode.
A SYNC of `s` completes once `durable_now >= s`. SYNCs complete in their
order. In durable mode, `durable` becomes the largest sequence acknowledged;
in replicated mode it follows `durable_now` whether or not a SYNC is pending.

- **DSYNC.** The log is opened `O_DSYNC`, so a write is on media at its
  completion. No flush is issued.
- **FDATASYNC.** A SYNC raises `flush_target`. When its sequence is above
  `flushed` and no flush is pending, out or delayed, it asks for one.
  Poll makes it due at once, or `sync_delay_ns` after the first SYNC of a
  batch; a delay's expiry also raises `flush_target` to `written`. A due
  flush (`FSYNC | DATASYNC`) is issued once `written >= flush_target`. Its
  completion sets `flushed` to the `written` of its issue. A SYNC left
  over makes the next flush due.
- **The store's own flush** (`flush_request`, FDATASYNC only) is issued as
  soon as none is out, without waiting for `flush_target`. It is asked
  for:
  - by freeing, after a superblock write;
  - by a completed superblock write that raised the floor, while `READY`;
  - by a STORE held for a slot or for versions, and at a poll while the log
    has no room, while a RECLAIM or base term waits for the media and
    `written > flushed`;
  - once the written bytes no flush covered pass half the ring, and by a
    STORE held for the media floor (decisions/tail-ring);
  - by a flush that failed.

  A flush that was out when the request came is followed by another.
- **Replicated write-behind.** `VSR_REPLICATED` uses ordinary SYNC operations
  for the handoff fences (decisions/few-records-are-flushed). Other transactions
  do not need a core SYNC. In FDATASYNC mode the store
  flushes `flush_interval_ns` after a poll sees `written > flushed`.
  In DSYNC mode every write is already on media.
- **Idle floor** (decisions/durable-floor). When `durable` passes the
  floor of the newest superblock and no record was packed since `durable`
  last advanced, poll arms `flush_interval_ns`, which a later advance does
  not restart. If no record was packed since the last advance when it
  expires, a superblock write carries the new floor. Otherwise that record
  carries it in its `flushed` field.

`vsr_io_store_media` says whether a sequence is on media: `OK` once
`durable_now` reaches it, `RETRY` before that, and `FAILED` when the store
is fenced and will never write it. The snapshot module asks
it before it carries out a DROP (decisions/checkpoint-media-order).

Poll runs the sync delay, the write-behind interval and the idle floor
only while `READY`. In durable mode the sync delay is armed on the
replica's SYNC deadline handle and the idle write on its FLUSH handle. In
replicated mode the FLUSH handle carries the earliest of the flush deadline
(for SYNC batching or write-behind) and the idle write.
The FLUSH handle also carries the delays before failed operations are made
again ("Failed operations of a running store"). `vsr_io_store_deadline`
reports the earliest of all of these, which is what poll arms on the FLUSH
handle in replicated mode.

### Failed operations of a running store

A `READY` store makes a record, header or superblock write, a flush, a
growth's FALLOCATE, a cold read or the load of a held transaction's clients
file that failed again, for as long as it takes
(decisions/store-waits-for-disk). The classes of an errno are those of an
open (`vsr_io_store_fault`, [store-open.md](store-open.md) "Shortages and
errors"): all but the last are tried again. A short write is an `EIO`. An
error of the last class fences the store.

Each kind has a wait of its own (`store->waits`): the record of an open, the
write path (writes, superblocks and flushes), the growth, the cold read and the
clients file's load. One never holds the work of another. A delay is 10 ms,
then doubles up to 1 s, and counts from the first poll after the failure. A
wait is over, and its delays start over, once nothing of its kind that failed
is left. `waiting` is the errno of the first wait in that order. After them come
two that have an errno and no delay, since the core makes those operations
again: the last clients file that a CAPTURE or a FETCH couldn't write, until one
can, and the last SNAPSHOT_SYNC that failed, until one works
(`vsr_io_store_file_failed`). A change of `waiting` sets `status_changed`, which
the replica's poll turns into a STATUS op.

- **A write.** It keeps its place in the write ring, so `written` stops
  before it. While one failed nothing new of the write path is issued. After
  the delay the failed ones go out, oldest first, with the same bytes, and
  never while the first try is out. A superblock goes to the same copy with
  the same bytes, floor and revision; only its success counts them.
- **A flush** (decisions/failed-flush-writes-again). `written` goes back to
  `flushed`, and nothing is issued until the writes and the superblock that
  are out completed (`rewinding`). `issued` then goes back to
  `flushed_floor`, so everything above it is written again from the ring,
  cut where a write would be longer than the write-behind hold lets one be. If a
  superblock was written since the last good flush, one is written again into
  the same copy, and the slots that waited for that flush are `FREEING` again.
  The next flush follows all of it. A segment whose header is written again
  keeps its phase.
- **A growth.** It is mostly asked for ahead ([store-room.md](store-room.md)
  "Growth ahead"), and then nothing waits but a STORE that does need the slot.
- **A cold read.** The LOAD stays first of the cold ones, without its slab,
  and is resolved and read again after the delay. The cold LOADs behind it
  wait; hot ones are answered meanwhile ("Loads").
- **A clients file.** `base_resume(RETRY)` makes the store want the file again,
  which the module then loads from its start. The RESTORE or PUBLISH stays held,
  and the STOREs behind it.

While the disk fails the write-behind hold stops the packing, in both
durability modes, and the core then stops taking requests by its own limits.

A replica that is stopping sits out no delay. Each failed operation is tried
once more at once, and the store is fenced when that fails too, which ends
every held op and lets the detach go on.

### Indexes

`index_apply` applies a record from its bytes: the ring copy of a STORE,
or a recovery chunk (decisions/index-apply). It checks every change
descriptor against the record's length first, then applies each change:

| Change | Effect |
| --- | --- |
| APPEND | An empty change or a zero `first` is `CORRUPT`. Each entry must be the next op at `log_end`, or all lie in `[log_begin, log_end)`: then each is stored again (decisions/uncommitted-tail-moves). Its version must name the same client, else `CORRUPT`; it moves to the versions table, the ring takes the new one, and the end and `previous` links stay; `reindexed` is set. Its op ring slot takes the version; a slot holding another op means an unreclaimed revision still names it: `FAILED`, or a refusal in a recovery. A client's entry links `previous` to the client's retained op, and becomes the retained op. The client entry is created when absent. |
| TRUNCATE | A zero `first`, or one below `log_begin`, is `CORRUPT`. From `log_end - 1` down to `first`, each version moves to the versions table, whose rows the STORE waited for, with `truncated` set to the sequence, and leaves the ring. A client whose retained op it was falls back to `previous` when that op is still current and at or above `log_begin`, else to none. |
| CLIENTS | An empty change is `CORRUPT`. Per record: a zero id or number is `CORRUPT`. A greater number replaces the client's record; an equal number with another op is `CORRUPT`; a lower number is ignored. |
| HARD_STATE | Decoded into the hard-state copy. Invalid restart fields and decreases in `promised` are `CORRUPT`. |
| PUBLISH | The anchor is replaced, its manifest copied out of the ring. The latest capture becomes the base at the capture's sequence, through the capture's offsets, and a loaded base file at this sequence, through its own. Any other snapshot than the current base becomes the base at this sequence, the entries' offsets unchanged: a witness keeps no records, and recovery loads the file after its scan. |
| RESTORE | An op of `UINT64_MAX`, or one whose `op + 1` is below `log_begin`, which would leave a gap, is `CORRUPT`. The anchor is replaced. When `op + 1` is above `log_begin`, `log_begin` becomes it, recorded in the trim history, and `log_end` is raised to at least that; the ring keeps the older ops for older revisions. The table keeps only the entries its loaded file covers, none when no file was loaded. The retained ops are then rebuilt over `[log_begin, log_end)`, which creates an entry for each client that has one. |
| TRIM | A zero `first` is `CORRUPT`. Clamped to `log_end`; at or below `log_begin` it does nothing. Clients whose retained op it passes lose it; `log_begin` moves, and the trim history records it. |
| IDENTITY | Only once, in sequence 1, else `CORRUPT`. The superblock is rewritten to carry it. |

A change that contradicts the log, or of an unknown type, is `CORRUPT`,
and an index at capacity is `FAILED`, or a refusal in a recovery
(`vsr_io_store_refuse`, [store-open.md](store-open.md) "Refusals"). The
empty log takes its bounds from the first APPEND, TRIM or RESTORE.
TRUNCATE, a TRIM that moves
`log_begin`, and RESTORE set `reindexed`, and RESTORE sets `restored`. An
entry left with no record, no retained op and nothing staged is deleted.

The indexes are fixed arrays:

- **Op ring**: `ops[op % max_entries]` holds the current version of every
  op in `[retained_begin, log_end)`: its record's sequence, offset and
  length, the change and entry index in it, the client and `previous`.
- **Versions**: `max_entries` rows of `(op, appended, truncated)` and the
  location, valid at the revisions in `[appended, truncated)`.
- **Trim history**: up to 64 `(sequence, log_begin)` events of TRIM and
  RESTORE. RECLAIM reads `retained_begin` from it
  (decisions/retained-begin). When it is full, a new event overwrites the
  newest one, so the revisions between the two report the older
  `log_begin`, which retains more.
- **Client table**: open addressing with linear probing and backward-shift
  deletion, so no tombstone accumulates. Each entry holds:
  - the completed record's location;
  - the retained op;
  - the record's offset in the current base file;
  - the offset of the latest capture;
  - the record staged from the file being loaded.

**RECLAIM** of `oldest` returns `EINVAL` above `readable + 1` or outside
`READY`. It raises `reclaim` (a lower `oldest` changes nothing) and
completes `OK` at once. It applies only as far as the sequence on media
(`reclaimed`, decisions/freeing-floor):

- `retained_begin` moves to `log_begin` as of that revision, and the op
  ring is cleared below it;
- versions truncated at or below it are dropped;
- slots are freed ([store-format.md](store-format.md) "Freeing").

### Loads

`vsr_io_store_load` returns `EINVAL` for:

- a zero op, no read, or a state other than `CREATING` or `READY`;
- a sequence above `readable` or below `reclaim`;
- a RECOVERY type (only `vsr_io_store_open` answers it) or a type out of
  range;
- a zero `max_count`, or a LOG with `first > end` or `max_count >
  batch_entries`;
- a full queue.

It then resolves the records the load needs into `load_refs`. A load
that resolves to a status completes with it at once:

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

Loads queue in FIFO order. A load whose records are all in the ring when it
is looked at is built as soon as a lease and a slab are free, past any cold
load ahead of it (decisions/hot-loads-pass-cold-reads). The store copies
each record once into the slab, cuts a batch before the record that would
not fit, and takes the lease over it (`vsr_io_lease_alloc`). The result is
a `vsr_loaded` graph in the lease's region, with spans into the slab
(decisions/hot-load-copies). An empty result takes no slab.

The cold loads, those resolved hot whose records left the ring included,
are read in their order, the first with one `READ | FIXED_FILE |
FIXED_BUFFER` into a pool slab (decisions/max-record-bytes):

- each replica has at most one cold read in flight, of the block-aligned
  range covering its records, and none while the cold load ahead waits for a
  lease; it waits for a free slab and executor slot;
- the batch is cut where the range would pass the slab, leave the
  segment, go back before its first record (an op stored again), or reach
  a record above the media floor, and a read whose first
  record is above it waits;
- a base-file read takes a whole slab from the record's block, through
  `base_slot`; it is resolved again when issued, since a PUBLISH or
  RESTORE packed meanwhile may have moved the record, and it is `RETRY`
  when no base file is open, as between a RESTORE and the next file: the core
  asks again;
- on completion each record's header and sequence, and its payload CRC,
  are checked, and the entries are decoded with spans into the slab,
  whose reference the lease takes. A hot record's CRC is not checked.

A LOG result stops before the entry that would pass `max_bytes`, never
before the first; only command bodies count against it. `next = first +
count`. Every `OK` completion, an empty one included, names the lease
that holds the graph. A result that fails to decode releases its lease
and completes `CORRUPT`, or `FAILED` when it passes the decoder's limits.
A CLIENT record whose id is not the load's is `CORRUPT`.

### Clients, captures and base files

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
  `base_record` compares request numbers and stages the record in the
  client's entry (decisions/base-files), where no LOAD sees it:
  - a zero id or number, or an offset of `UINT64_MAX`, is `EINVAL`;
  - an equal number must name the same op, else `EINVAL`;
  - a lower number is ignored, and the file doesn't cover that entry;
  - a client only the file holds takes an entry at once, which nothing
    deletes while its record is staged; a table full with two histories is
    `ELIMIT`.

  `base_resume(OK)` packs the held transaction, which applies the file;
  if no load began, the file counts as empty. When no transaction waits,
  `base_end` applies the file at once. `vsr_io_store_base_set` makes a
  snapshot the base directly, through the latest capture's offsets when
  it is the latest capture, else through what is staged; only the unit
  tests call it.

  Applying a base replaces each record of a lower number than the staged
  one with a file-only record (sequence 0, the file offset). It points each entry at its file offset, and sets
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

  It owns the leases and the pool the loads use, and gives the core the
  store's room.
- **Replica** (`src/io/replica.c`): `check`, `size` and `init` at attach,
  `close` at detach, and `status`. Detach waits while packed bytes are
  unwritten, unless the store is fenced.
- **Snapshot module** (`src/io/snapshot.c`):
  - captures through `snapshot_clients`, `vsr_io_store_hot` and the
    capture calls;
  - loads base files through the base calls;
  - keeps `base_slot` on the current base file
    (decisions/snapshot-base-slot);
  - fsyncs the directory through `dir_slot`, and holds a DROP on
    `vsr_io_store_media`.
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
  contradicts, `FAILED` for a full index or a slot it finds no way to free. The store fences, since a non-OK STORE fences the replica
  (`vsr.h`).
- **During an open**, [store-open.md](store-open.md) says what each failure
  does.
- **A failed write, flush, growth or cold read** of a `READY` store is made
  again ("Failed operations of a running store"); an error that no wait ends
  fences.
- **Load errors**: a short read that leaves a record incomplete, or a
  header, sequence or CRC that doesn't match, is `CORRUPT`, which doesn't
  fence the store. A LOAD that ends in a prepare arms a wake within 10 ms.
- **Base load**: `base_resume(RETRY)` makes the store want the file again,
  after the clients file's delay or, in a recovery, the open's. Any other
  non-OK status fails the held transaction, `REFUSED` as `FAILED`, and fences.

## Tests

- `tests/unit/store.c` drives one store over a fake executor and an
  in-memory disk. The disk checks alignment and registered regions, and
  asserts that no block gets other bytes and that no write is longer than
  the hold allows. It can tear and lose writes, the file's size and the names
  no FSYNC covered. A failed flush drops the blocks it was to cover, and no
  later flush may succeed before they are written again.
  The cases cover:
  - the checks, creation and its crashes (the names are in
    [store-format.md](store-format.md) "Tests"), packing and the holds
    (versions, write-behind, the media floor, slots), and a STORE that
    passes over the records of a hot result still held;
  - the wrap and seal edges, SYNC in both modes, the sync delay, growth,
    the idle superblock, and replicated mode: its flushes, its floor and
    both its deadlines on one handle (`test_replicated_*`);
  - a disk that fails for a while: writes, short ones and superblocks
    included, flushes, a ring full of unflushed bytes, growths, cold reads, the
    last try of a stopping replica, the errors that fence, and the order of
    `waiting`;
  - what `vsr_io_store_media` answers in both modes, before and after a
    flush and once the store is fenced;
  - every change type, the index limits, hot loads (the copy, the cut, the
    wait for a slab or a lease, passing a cold read out or failing) and cold
    ones (their order), and `RETRY`;
  - captures, base files, freeing, recovery, and the failed operations of
    an open (`test_open_*`).

  A seeded random walk (`test_walk`), in both durability modes, of STOREs,
  SYNCs (that walk uses idle time instead in replicated mode), RECLAIMs, LOADs, captures,
  writes, flushes and growths that fail, and crashes (torn writes, lost
  blocks, flipped bytes) checks each recovery against an independent reading
  of the image, and reads the model's log and client records back.
- `tests/fuzzy/recovery.c` runs that walk from libFuzzer input instead of
  a seed.
- `tests/integration/engine.c` has a group whose hot LOG result stays in the
  core's log cache while the ring wraps, with every STORE going on.
- `tests/integration/crash_points.c` crashes a replica at each record its
  engine submits and at each completion, in both durability and both sync
  modes. A restart over a whole log recovers at least what an `OK` SYNC or a
  flush covered.
- `tests/unit/engine.c` has a running store that waits for a full disk: its
  STATUS ops, and the STOP and detach during the wait.
- `tests/integration/engine.c`, and `uring_faults.c` over real rings, fail a
  backup's record writes for a while. The group commits meanwhile, and the
  backup writes everything and recovers it. `engine.c` also fails every read of
  a backup that has to apply cold entries (`test_read_errors`).
- `tests/integration/full_disk.c` runs groups of three whose disks are full, fail
  or hang, on one member and on all, in both durability and both sync modes. No
  replica fails or is restarted for it, and every answered request is on every
  member afterwards, also once all have crashed and started again. Its `hot`
  case hangs the primary's reads while every record it loads is in the tail
  ring: the group goes on answering, also past a client's cold read that hangs
  (decisions/hot-loads-pass-cold-reads).

## Known limits

- A CLIENTS record with an equal number is checked by its op only
  (open/store-client-equal-number-op-only).
- A SYNC's flush waits for the latest SYNC's target
  (open/store-sync-waits-for-latest-target).
- A cold read that fails holds the cold loads behind it. Once one has been
  out for the view timeout the member waits for its disk and stands aside: as
  primary it falls silent and the others lead, and it calls for no view, so
  the group answers again after a view change and its views then stand
  (decisions/stuck-disk-stands-aside).
- A RECLAIM far ahead of the SYNCs is flushed for only once the log has no
  room (open/store-reclaim-flush-cadence).
- A PUBLISH of the latest capture relies on no capture overlapping it
  (open/store-publish-capture-offsets).
- The store runs only on a file (open/store-block-devices). Its I/O
  completes through interrupts, never IOPOLL (open/uring-store-iopoll).
- The client table grows with every incarnation ever seen, bounded only
  by `max_clients` (open/core-retire-client-incarnation).
