# Snapshots

Covers: `src/io/snapshot.c`, `src/io/snapshot.h`
Contract: `include/vsr-io.h`; `docs/vsr-api.md` "Log and checkpoint transfer"
Tests: `tests/unit/snapshot.c`, `tests/integration/snapshots.c`, `tests/integration/crash_points.c`

## Purpose

A checkpoint has two halves. The library owns the envelope and the client
table; the application owns the image. The snapshot module does the
library's half of the core's joint snapshot ops
(decisions/joint-snapshot-ops). Each checkpoint's client table is a file of
its own, `clients-<id>` in the replica's directory
(decisions/client-table-files). The module:

- writes that file at SNAPSHOT_CAPTURE, makes it durable at SNAPSHOT_SYNC,
  pulls it from a peer at SNAPSHOT_FETCH and unlinks it at SNAPSHOT_DROP;
- forwards each of those ops to the application for its half, and
  completes the op to the core only when both halves are over;
- serves its files to peers over library streams;
- loads a file into the store's client base when the store asks for one:
  a held RESTORE, a PUBLISH of a file the store does not have open, or the
  recovered anchor;
- keeps open the files the store reads through `store.base_slot`.

The manifest bytes that peers see in CHECKPOINT messages and log offers
are the application's alone: the library finds its own half by the
snapshot id.

The file's byte layout is in [store-clients.md](store-clients.md#clients-file).
This doc does not repeat it.

## Invariants

1. Every op the module takes completes to the core exactly once, and only
   once both halves are over: the library's file work and the caller's
   completion. An op the module refuses completes at once, with the
   status it returned, no data and no lease.
2. An `OK` CAPTURE or FETCH completion carries an engine lease over a deep
   copy of the caller's checkpoint. Every other completion carries no data
   and no lease, and releases the lease reserved for the op
   (decisions/snapshot-op-leases).
3. One CAPTURE op is in progress at a time per replica: a CAPTURE is
   refused while an earlier one has not completed to the core, even once
   its writer is done. One FETCH that transfers, or one base load, at a
   time uses the reader. A FETCH of a held id uses neither.
4. A CAPTURE's table holds no CLIENTS change past the task's sequence.
5. A fetched file takes its final name only after every byte verified and
   the stream's END reported `OK`. Until then it is `clients-<id>.tmp`
   (decisions/snapshot-fetch).
6. The library half of a FETCH never reports `CORRUPT`: damaged received
   bytes complete it `FAILED`. `CORRUPT` from the module reports damage to
   the replica's own files: its captures and its base loads. The caller's
   status of a forwarded FETCH reaches the core as the caller gave it,
   `CORRUPT` included.
7. A file is served only while it is complete (`WRITTEN`, `SYNCING` or
   `DURABLE`, with its file on disk), has no CAPTURE outstanding, is not
   being discarded or dropped, its module is not closed and its replica
   is not stopping (decisions/snapshot-serving). A fetched file is
   servable once renamed, while its FETCH's caller half is still out.
8. A file with a served stream reading it (`readers > 0`) is never
   unlinked. A DROP of it completes, and its unlink waits for the last
   reader's end.
9. At most `VSR_IO_SNAPSHOT_FILEOPS` (4) executor records of a replica's
   module are in flight. Each is a `VSR_IO_SLOT_CLIENTS` slot owned by the
   replica and matches one used file operation.
10. Each engine file slot the module holds has exactly one holder: an
    entry's kept slot (`file_slot`), an entry's job slot (`tmp_slot`), or a
    serve.
11. `store.base_slot` is set by this module alone, once the store's
    initialization has set it to -1. It names the kept slot of the entry
    whose id is `store.client_base_id`. It is -1 when that entry has no
    kept slot, or runs its DROP or DISCARD job, and no cold read is in
    flight (decisions/snapshot-base-slot).
12. A kept slot is released only while its entry has no job and no core op
    in progress, it is neither the base, the latest capture nor the pending
    base, and no cold read is in flight. The DROP job of an entry with a
    kept slot, the base's included, also starts only while no cold read is
    in flight.
13. A RELEASE of a kept slot never makes the module refuse a SNAPSHOT_SYNC
    or a DROP (decisions/snapshot-sync-and-drop).
14. Neither half of a DROP deletes a file before the store revision the
    DROP names is on media, unless no revision names the snapshot
    (decisions/checkpoint-media-order).

## How it works

### Ops and halves

| Core op | Library half | Caller half |
| --- | --- | --- |
| CAPTURE | Generates the id, snapshots the client table, writes `clients-<id>` | Freezes its state and returns its manifest with that id |
| SNAPSHOT_SYNC | `FSYNC DATASYNC` of the file, then `FSYNC` of the directory | Makes its own files durable |
| FETCH | Pulls `clients-<id>.tmp` from the peer, verifies it, renames it | Pulls its image over a caller stream or any channel |
| INSTALL | None: the engine forwards it, and issues a recovery's first one itself ([store-open.md](store-open.md) "The application's image") | Loads its image at the checkpoint's op |
| DROP | Holds the op until the media allow it; after the caller's half, unlinks `clients-<id>` once no served stream reads it | Deletes its files once its own readers drain |

The engine routes CAPTURE, FETCH, SYNC and DROP to
`vsr_io_snapshots_capture`, `_fetch`, `_sync` and `_drop`. Each returns
`OK` when it takes the op, or the status to complete it with at once. A
malformed call (op id 0, no task, a replica out of range) returns
`EINVAL`, which the engine completes `FAILED`. Each checks the task
before it checks for a closed module: a task with no checkpoint is
`FAILED` even after close.

A taken op is forwarded to the caller from the module's next poll, with
the core's op id. A CAPTURE is forwarded with the module's copy of the
task, whose checkpoint template carries the new id. Every other op is
forwarded with the core's own task. When the forwarded ring is full, the
rest wait for a later poll. A DROP may wait longer (see "DROP").

The caller's COMPLETE of a forwarded op reaches
`vsr_io_snapshots_forwarded_done`, which returns `EINVAL` for an op id no
entry forwarded. The engine asks `vsr_io_snapshots_owns` whether an op id
is one the module forwarded. The caller's half of a CAPTURE or FETCH
counts as `FAILED` when its `OK` carries no checkpoint, a checkpoint of
another id, or one whose copy does not fit the lease region. The copy is
made during the call, so the engine hands the caller's lease back right
after.

Each op has its own settle: `capture_settle`, `fetch_settle`,
`sync_settle` and `drop_settle`. A settle runs at each half's end and
completes the core op through `op_complete` once its rule holds.

### The registry

A replica's module keeps one registry entry per snapshot id it holds,
`core.limits.transfers + VSR_IO_SNAPSHOT_EXTRA` (4) entries in all. An
entry is created by:

- a CAPTURE, as `WRITING`;
- a FETCH, as `FETCHING`;
- a base load of an id the registry does not hold: a recovered anchor, or
  a RESTORE's file. It starts `DURABLE`;
- a DROP of an id the registry does not hold, for that DROP's duration.
  It starts `DURABLE`, with no file on disk.

A DROP's job frees it, whatever its unlink's outcome. So does a failed
CAPTURE or FETCH, once its file is gone, and a failed load of an entry with
no file on disk and no op in progress: one the load created.

An entry's `state` is one of `WRITING` (a CAPTURE writes it), `WRITTEN`
(complete, not durable), `SYNCING`, `DURABLE`, `FETCHING` (a library stream
fills its `.tmp`) and `DROPPING` (its unlink is due or under way).
`on_disk` says that its file exists; while `FETCHING` it says that the
`.tmp` exists. `bytes` is the complete file's size, served as one write.
`sequence` is the local sequence at which the file is authoritative: the
CAPTURE task's, or the sequence of the first base load that adopted the
file. It is 0 until then.

### Jobs and file operations

Every asynchronous activity is a job that runs one executor record at a
time, on a registry entry or on a served stream. An entry's jobs are
`WRITE`, `DISCARD`, `LOAD`, `FETCH`, `SYNC`, `DROP` and `RELEASE`. An
entry's `step` names the record to issue next, or `IDLE` while the job
waits: for the writer to stage bytes, for chunks, or for the caller.

The module plans in its poll and builds records in its prepare.
`vsr_io_snapshots_complete` advances the job from the record's
completion. A record's slot has kind `VSR_IO_SLOT_CLIENTS` and the replica
as owner. Its `sub` names the actor (an entry or a serve) and its cookie
names the step.

Each record borrows one of the module's `VSR_IO_SNAPSHOT_FILEOPS` file
operations, which also hold the path bytes the record names until it
completes. A path is `<store.path>/clients-<id>`, with `.tmp` for a
FETCH's job. Paths resolve against `store.dir_fd`.

### CAPTURE

`vsr_io_snapshots_capture` takes the op in four parts.

1. It checks the task. It returns `FAILED` when the task has no
   checkpoint, or when `store.clients_sequence` is past the task's
   sequence. It returns `RETRY` when the module is closed, or while an
   earlier CAPTURE is outstanding (invariant 3).
2. It reserves an engine lease, a staging slab and an engine file slot,
   and returns `RETRY` when any is missing.
3. It draws the id from the engine's generator, `vsr_io_engine_random`
   (decisions/engine-entropy), and redraws it while it is zero or held.
   It takes a registry entry for that id, and returns `RETRY` when none is
   free.
4. It deep-copies the task's checkpoint into the module's template with
   that id, its manifest coalesced into one span, and returns `FAILED`
   when the copy does not fit. It then snapshots the client table into
   the writer's table with `vsr_io_store_snapshot_clients`, which also
   sets the store's capture floor.

The engine routes a batch's CAPTUREs after its LOADs, STOREs, SYNCs and
RECLAIMs (decisions/one-client-record-version). The table therefore holds
the batch's STOREs, and no later STORE enters it.

The writer opens `clients-<id>` with `O_RDWR | O_CREAT | O_EXCL`, mode
0644, without `O_DIRECT`, so its chunks need no alignment. At each poll it
stages bytes into its slab: the header, then each table entry's record,
then the trailer. The header carries the cluster, the id, the task's op
and sequence, and the count. A record's bytes come from one of two places:

- A log record (nonzero `record.sequence`) is read from the tail ring when
  `vsr_io_store_hot` finds it there. Otherwise a block-aligned cold read
  from the log's slot (`store.log_slot`), covering the record, brings it
  into the cold slab. The CLIENTS transaction is checked whole: its
  header, its CRCs and its change descriptors. The client record is
  located through its change and index, and must name the entry's client
  and number.
- A file-only record (`record.sequence` 0) is always read cold from the
  base file through `store.base_slot`: one slab's worth from its offset,
  bounded by `result_bytes`, CRC-checked, and checked to name the entry's
  client and number. The store gives such a record for a client only the
  base file holds, or one whose log slot was freed under the base.

Each record is staged with a fresh CRC of its bytes.
`vsr_io_store_capture_offset` records its offset in the new file. The
writer extends the trailer's CRC as it stages the header and each record
without its own CRC. The slab is written (`WRITE`, fixed file and fixed
buffer) when the next record or the trailer does not fit, and at the end.

The library half ends in `writer_finish`. On success the entry becomes
`WRITTEN`, `bytes` takes the file's size, its slot becomes the entry's
kept slot, and `vsr_io_store_capture_end(id, sequence)` makes it the
store's `last_capture` and releases the capture floor. On failure
`capture_end` gets a zero id, which releases the floor only. The writer's
slabs go back either way.

`capture_settle` waits for both halves and for the entry's job to end.
Both `OK`: the core op completes `OK` with the checkpoint copy under the
lease, and the entry stays `WRITTEN`. Otherwise a file on disk is first
discarded (closed and unlinked), then the op completes with the caller's
status when it failed, else the library's, and the entry is freed.

The caller hears nothing of a capture that the library's half failed, so it may
hold an image that no op names again. While a disk is full the core takes one
capture after another, and each could leave one. A capture that completed `OK` is
followed by its SYNC before the core takes another, so the caller deletes an
image that had no SYNC when the next CAPTURE comes (`include/vsr-io.h`, "Snapshot
ops are joint").

A caller that fails while the writer still runs sets `aborted`. The writer
stops staging at its next idle step and ends `CANCELLED`, and the
caller's status is the one reported. The core schedules captures; the
engine never retries one.

### SNAPSHOT_SYNC

The core issues one in both durability modes, and stores the PUBLISH or
the RESTORE of the checkpoint only after its `OK`
(decisions/checkpoint-media-order).

`vsr_io_snapshots_sync` returns `FAILED` for a task with no checkpoint,
an id the registry does not hold, an entry being written, fetched or
dropped, or an entry with no file on disk. It returns `RETRY` when the
module is closed, and while another op or a job other than RELEASE is on
the entry. Otherwise it takes the op, the entry becomes `SYNCING`, and the
op is forwarded while the library half runs.

The library half is an `FSYNC` with `DATASYNC` of the file, then an
`FSYNC` of the directory. The file is synced through its kept slot, or
through a transient read-only open that is closed again before the
directory's sync.

A SYNC of an entry whose RELEASE has not issued its CLOSE cancels the
RELEASE and syncs through the kept slot. A RELEASE whose CLOSE is in
flight is followed: the SYNC starts with a transient open once it
completes (`job_next`).

The directory is synced through `store.dir_slot`. The store opened it
before its log, so it is open before any SYNC can come
(decisions/log-created-aside).

A half that fails for a reason that can pass answers `RETRY`: the image is
lost, and the core drops it and takes another
(decisions/snapshot-sync-and-drop). `sync_settle` completes `OK` only when both
halves did. A half that fails for good wins over a `RETRY`, and the caller's
status over the library's. The entry becomes `DURABLE` on `OK`, and `WRITTEN`
otherwise. The `RETRY` of a busy entry costs the image too, but the core issues
no other op on a snapshot that it syncs.

### FETCH

`vsr_io_snapshots_fetch` returns `FAILED` for a task with no checkpoint or
a zero id, and `RETRY` when the module is closed.

An id the registry already holds is taken with a reserved lease and
forwarded at the next poll, with nothing transferred and the entry's
state unchanged. It returns `RETRY` while the entry has an op in progress,
is being written, fetched or dropped, or has no file on disk, and when no
engine lease is free.

For any other id, the module returns `RETRY` in any of these cases:

- the reader is busy with another FETCH or a base load;
- `task->peer` resolves to no node in the authorization table
  (`vsr_io_links_lookup`);
- an engine lease, the reader's slab, an engine file slot or a registry
  entry is missing;
- the stream module refuses the stream.

Otherwise it opens a library stream (`VSR_IO_STREAM_LIBRARY`) to that
node. Its request is a `vsr_io_wire_library_request` of kind `CLIENTS` for
the cluster, `task->peer` and the id, pinned in the module until the
stream ends. The temporary file `clients-<id>.tmp` is opened with
`O_WRONLY | O_CREAT | O_TRUNC`. `basis` is passed through; the library half
does not use it.

Chunks arrive through `vsr_io_snapshots_stream_data`, in order, into a
ring of `stream_window` held chunks. Each chunk is copied into the reader
and parsed as it arrives; the reader's slab keeps only the bytes not yet
parsed. The reader checks:

- the header, which must name this cluster and id, with a count no larger
  than `max_clients`;
- each record, bounded by `result_bytes` and by the slab, with its CRC;
- the trailer's CRC and count;
- that nothing follows the trailer.

Each chunk is written to the temporary file at its offset, one write at a
time and in arrival order, once the file's open succeeded, and its DATA op
is completed with `vsr_io_streams_data_done` once its write completes.
Once the fetch has failed, every held chunk is completed at once, after
the write in flight. A chunk that arrives after the failure, out of order
or beyond the window is completed at once, unwritten.

`vsr_io_snapshots_stream_end` reports the stream's end. When no record is
in flight and no chunk is held, `fetch_end_decide` settles the outcome:

- The END is `OK` and the reader has passed the trailer: the temporary
  file is closed and renamed to `clients-<id>` (`RENAMEAT`). The entry
  becomes `WRITTEN`, its `sequence` stays 0, `transferred` is set, and the
  FETCH is forwarded.
- Any other outcome, or a failed rename: the temporary file is closed and
  unlinked, if its open succeeded, and the core op completes with the
  library's status without involving the caller (see "Failure
  handling"). The unlink's own failure is not reported.

`fetch_settle` completes `OK` once the caller answers `OK`. When the
caller fails and this op's own stream wrote the file (`transferred`), and
no load has adopted it (`sequence` 0), the file is a private partial
object: it is discarded, or marked `DROPPING` for unlink after its
readers. A file a FETCH found already held stays whatever its caller
answers: the core's hold of the earlier FETCH covers it
(decisions/snapshot-fetch). A failed caller's status reaches the core
unchanged.

### DROP

`vsr_io_snapshots_drop` returns `FAILED` for a task with no checkpoint or
a zero id, and for an entry being written, fetched or dropped. It returns
`RETRY` when the module is closed, while another op or a job other than
RELEASE is on the entry, or when an unknown id finds no free entry. An id
the registry does not hold gets an entry for the DROP's duration. That
covers a file an earlier run left, or none at all.

The task's sequence names the store revision from which the log no longer
needs the snapshot. A crash may bring back an older one until that
revision is on media, so the op is forwarded only then
(decisions/checkpoint-media-order). Each poll asks `vsr_io_store_media`
for the sequence:

- `OK`: the op is forwarded.
- `RETRY`: it is held. The entry keeps its state and its kept slot, its
  file is still served, and the module asks the store for no flush.
- `FAILED`: the store writes no more, so the media will always name the
  snapshot. The op completes `OK` without the caller. The job closes the
  kept slot, unlinks nothing, and the entry is freed. Both halves' files
  stay for the next run. While a served stream reads the file, the op
  completes at once and the job waits for the stream's end.

Two kinds of snapshot are named by no revision, on media or still to be
written, and the DROP of such an entry is forwarded without asking
(`unrecorded`):

- one whose CAPTURE or transferring FETCH was taken once the store already
  wrote no more;
- a lost image: this run captured or transferred it, and its SNAPSHOT_SYNC
  ended `RETRY`, so the core named it in no STORE (`unnamed`). One that an
  earlier SYNC made durable, or whose file a later FETCH found here, isn't: a
  revision may name it.

On the caller's `OK` the entry becomes `DROPPING` with its unlink due. The
poll starts the DROP job once the entry has no reader and no job, so the
job follows a RELEASE in flight. While the entry keeps a slot, the poll
also waits until no store cold read is in flight (`store.cold_active`),
whether the caller completed the DROP or it was given up. The job closes
the kept slot, if any, then unlinks `clients-<id>`. `ENOENT` counts as
success. The core op then completes with the unlink's status, and the entry
is freed.

The poll decides this, not the prepare of the CLOSE. The store's prepare
runs between the two and may issue its next cold read, so a check there
could wait forever. When the job starts on the base's entry,
`store.base_slot` becomes -1 at once, so no read issued in the same
submission goes through the slot being closed. A CLIENT load that still
needs the dropped base then completes `RETRY`, as one does whenever no
base file is open, and the core asks again.

A DROP of a file a served stream still reads completes `OK` at the
caller's completion. Its unlink waits for the stream's end.

A caller that fails a DROP completes the op with its status and keeps the
file. An entry made for an unknown id is freed then.

### Base loads

The store asks for a clients file through `vsr_io_store_base_wanted`
(decisions/base-files, decisions/base-file-at-recovery). It asks for a held
RESTORE, for a PUBLISH of an id that is neither `last_capture` nor the
current base, and for the recovered anchor, once the application has
installed its image. It asks only when the role is FULL. The module's poll
starts the load itself with `vsr_io_snapshots_load_base(id, sequence)` while
the reader is idle, so the engine has nothing to call.

The load returns `EINVAL` for a zero id. It returns `RETRY` in any of these
cases, and the poll retries it:

- the module is closed;
- the reader is busy;
- the entry has a job, or is being written, fetched or dropped;
- no slab, engine file slot or entry is free. A recovery without a file slot
  waits for one as for any shortage of its open, through `base_resume`.

Otherwise it calls `vsr_io_store_base_begin` and runs a LOAD job on the
entry:

1. It opens `clients-<id>` read-only into a job slot.
2. It reads the file's size with `STATX`.
3. It reads the file into the reader's slab, each read as large as the
   slab's free room or the bytes left.

The reader parses each read as a FETCH's does, and also bounds each record
by the bytes left before the trailer. It reads a record longer than
`result_bytes` on to its CRC, over as many reads as it takes: only the CRC
tells a file of other limits from a damaged one. Each record goes to
`vsr_io_store_base_record`. The load ends when it has read the file's
size; the reader must then have passed the trailer.

`load_finish` ends the load. On `OK`:

- the job slot becomes the entry's kept slot, replacing any slot it kept
  (and `store.base_slot` with it);
- `bytes` takes the file's size, and `on_disk` is set;
- `sequence` takes the load's sequence if it was 0;
- the entry becomes the pending base;
- the load calls `vsr_io_store_base_end(id, sequence)`.

On every outcome it then calls `vsr_io_store_base_resume(status)`. A
failed load closes its slot, and frees an entry with no file on disk and
no op in progress.

A recovery load's merge applies in `base_end`, so the anchor is the base
at once. A held RESTORE or PUBLISH makes the file the base when the store
packs the transaction. Until then it is the pending base, and its slot
stays open.

### Serving

The stream module calls `vsr_io_snapshots_serve` at a library request
frame (decisions/snapshot-stream-hooks). The module checks, in order:

1. The request must have the current version and kind `CLIENTS`.
2. The replica is found by cluster (`vsr_io_engine_replica`, which skips
   a stopping replica) and must have the requested replica id.
3. The module must be open, the store `READY` and the entry servable
   (invariant 7).
4. The stream's serve must be free.

A failed check of the first three answers `NOT_FOUND`, of the last
`FAILED`. A served file increments the entry's `readers`, sets
`streams[stream].replica` and returns `OK`.

The serve, indexed by stream, then opens the file read-only from the
module's prepare into an engine slot, within the file-operation bound. On
the open's success it hands the stream one FILE write of the whole file
(`entry.bytes`) and a CLOSE `OK`, through the stream's handle. A refused
write closes it `FAILED` instead.

At the stream's end, `vsr_io_snapshots_stream_end` closes the slot and
drops `readers` (decisions/snapshot-serving):

- An end before the open was issued frees the serve and its slot at once.
- An end while the open is out closes the slot once the open completes.
- A failed open after the end closes no stream: the stream's index may
  carry another stream by then.
- An end after the open closes the slot, and drops `readers` when that
  CLOSE completes.

### Kept slots and the base slot

`base_track` runs at every poll and after each load. It keeps
`store.base_slot` on the base entry's kept slot (invariant 11). It ends
the pending base once the store packed it, or once its slot is gone. It
starts a RELEASE job (a CLOSE) on every other kept slot that invariant 12
allows.

The slots the module keeps open per replica are:

- the base file;
- the latest capture's file, so a PUBLISH of it makes it the base with no
  open in between;
- the pending base.

Transient slots come and go with their jobs: a capture or fetch being
written, a file being loaded, a file opened for its SYNC. A served stream
opens its file once more into a slot of its own
(decisions/snapshot-base-slot). A slot the module gives back is emptied by
the engine's FILES_UPDATE before it is free (`vsr_io_engine_slot_clear`,
decisions/link-descriptor-takeover); a slot whose open failed is freed at
once.

### Waits and deadlines

A step that finds no slab, engine file slot, file operation or executor
slot free waits. The module's file slots come from what the stores' own
leave (engine.md, "Engine file slots"), shared with the listeners, links
and streams (open/engine-snapshot-files-share-slots). `retry_later` arms the replica's CAPTURE deadline a
millisecond ahead (`SNAPSHOT_RETRY_NS`), and every later wait arms it
again. The popped deadline needs no dispatch: the poll that follows
retries.

An outcome the module decides in its prepare comes after the core's poll
and the links' prepare. `wake_now` therefore arms the deadline at
`io->now`, so the loop polls and prepares again at once
(decisions/snapshot-fetch). Such outcomes are:

- a name that does not fit `VSR_IO_SNAPSHOT_PATH_BYTES`, for an entry or a
  serve;
- a capture cold read that finds no slot: no base slot for a file-only
  record, no log slot for a log record;
- a serve refused for want of an engine file slot.

### Memory

`vsr_io_snapshots_size` sizes, for the core limits, `stream_window`,
`streams` and the store's `max_clients`:

- the registry;
- the writer's table of `max_clients` entries;
- the four file operations, each with two path buffers;
- the chunk ring;
- one serve per stream;
- the CAPTURE template's region.

Its alignment is 16. It returns `EINVAL` for a zero `stream_window` or
`streams`, and `ELIMIT` on overflow.

`vsr_io_snapshots_region_bytes` is a checkpoint copy's size: a
`vsr_shape_checkpoint` (the checkpoint, its epoch with two memberships of
`VSR_MAX_MEMBERS` members, and room for `VSR_MAX_SPANS` spans), the manifest
bytes, and 64 bytes of alignment slack. The copy needs one span, placed
after the manifest bytes, and the record's spare spans cover it and its
padding. The engine sizes its lease regions to the largest of this, the
message region and the load region.

Each replica holds up to three slabs: the writer's staging slab, its cold
slab, and the reader's slab. These are the three snapshot staging slabs of
the engine's reserve in `include/vsr-io.h`.

### Close

`vsr_io_snapshots_close` runs at a replica's detach. It returns `EBUSY`
while any of these holds:

- a file operation is in flight;
- a serve is not free;
- the writer or the reader is busy.

Otherwise it closes every kept and job slot, sets `store.base_slot` to -1,
and releases the leases of ops the stopped core no longer waits for. The
entries stay. A second close returns `OK`. From then on, ops whose task
checks pass return `RETRY`, base loads return `RETRY`, serves answer
`NOT_FOUND`, and the poll and prepare do nothing.

## Edges

- **Engine** ([engine.md](engine.md)):
  - The loop routes the four ops in batch order and completes a refused
    op at once, with `EINVAL` as `FAILED`. It forwards INSTALL itself.
  - It passes a caller's COMPLETE of a forwarded op to `forwarded_done`,
    then hands the caller's lease back with a RELEASE.
  - It sends CLIENTS completions to `vsr_io_snapshots_complete`.
  - It calls the module's poll before and after the replica's step, and
    its prepare each iteration.
  - The engine provides the leases, slabs, file slots
    (decisions/link-descriptor-takeover), the random generator and the
    CAPTURE deadline. The module completes core ops through
    `vsr_io_engine_complete_core`.
- **Store** ([store.md](store.md)):
  - The module reads `clients_sequence`, the table snapshot and the hot
    ring.
  - It reports offsets and the capture's end through `capture_offset` and
    `capture_end`.
  - It runs the base-load calls `base_wanted`, `base_begin`,
    `base_record`, `base_end` and `base_resume`.
  - It asks `vsr_io_store_media` what is on media.
  - It reads `client_base_id`, `last_capture`, `cold_active`, `log_slot`,
    `dir_slot`, `dir_fd` and `path`, and it alone writes `base_slot`.
  - The store's CLIENT loads read records of the base file by offset
    through `base_slot`.
- **Format** ([store-clients.md](store-clients.md#clients-file)): the
  layout the writer emits and the reader checks. The codec
  ([codec.md](codec.md)) encodes the header, trailer, library request and
  file name, and walks client records.
- **Streams** ([stream.md](stream.md)): the three hooks of
  decisions/snapshot-stream-hooks. The module also uses
  `vsr_io_streams_open`, `_write`, `_close`, `_handle` and `_data_done`.
- **Links** ([link.md](link.md)): `vsr_io_links_lookup` resolves a FETCH's
  peer to a node.
- **Core contract**: `vsr.h` and `docs/vsr-api.md` give each op's
  completion rules. The module follows them: an `OK` CAPTURE or FETCH
  carries its checkpoint under a lease, and a SNAPSHOT_SYNC that is
  neither `OK` nor `RETRY` fences the replica. After a `RETRY` the core drops
  the image and takes another (decisions/snapshot-sync-and-drop).

## Failure handling

The module records the last errno of its I/O in `error`. A core op's
status is decided as follows.

- **CAPTURE**:
  - At once: `FAILED` for a missing checkpoint, a table already past the
    task's sequence, or a template that does not fit. `RETRY` for a
    missing lease, slab, slot or entry, an outstanding CAPTURE, or a
    closed module.
  - Library half: `FAILED` for any of these:
    - the open fails, its name included;
    - a write fails or is short;
    - a cold read fails or reports more than a slab;
    - a cold read finds no slot to read from.

    `CORRUPT` for record bytes that fail their checks, or a cold read
    shorter than its record.
  - The caller's failure wins over the library's.
  - A failed capture's file is discarded before the completion. A
    discard's unlink failure is recorded in `error` only.
  - A library half that failed for a reason that can pass shows its errno in
    the store's `waiting`, until a CAPTURE or a FETCH writes a file whole. So
    does a FETCH's.
- **SNAPSHOT_SYNC**: the errno of a failed transient open, `fdatasync`
  (reported after the transient slot is closed) or directory `fsync` decides
  (`vsr_io_store_fault`): `RETRY` for one that can pass, which `waiting` shows
  until a SYNC works, and `FAILED` for any other. `FAILED` also for an entry
  that cannot be synced. `RETRY` also for a closed module, or while another op
  or job (not a RELEASE) is on the entry.
- **FETCH**:
  - The status of a library half that fails reaches the core without the
    caller: `RETRY` when the stream is lost (`CANCELLED` when the engine's
    close ends it); the source's `NOT_FOUND`, `FAILED`, or `RETRY` for a
    source with no file slot free.
  - `FAILED` for any of these:
    - a local open, write or rename error, or a name that does not fit;
    - bytes that fail verification, a record beyond the slab included;
    - an END short of the trailer;
    - a chunk out of order, or beyond the window;
    - a source's `CORRUPT` (invariant 6).
- **DROP**: the unlink's `FAILED`, other than `ENOENT`, reaches the core,
  which retries the DROP. The entry is freed all the same, so the retry
  finds an unknown id. If the store writes no more by then and the
  DROP's revision is not on media, the retry completes `OK` and the file
  stays. A DROP that completed under a reader reports no later unlink
  failure. A held DROP whose store stops writing completes `OK` with its
  files kept.
- **Base loads** report to the store through `base_resume`:
  - `CORRUPT` for a missing file (the store asks only for a FULL role), an
    empty read before the file's size, a parse failure, a file that ends
    before its trailer, bytes after the trailer, or a record `base_record`
    refuses with any status but `ELIMIT`;
  - `RETRY` for any other open error, a `STATX` or a read error that can pass:
    the store asks for the file again after its delay ([store.md](store.md)
    "Failed operations of a running store"), and it is loaded from its start;
  - `FAILED` for one that can't (a name that does not fit included), a read
    longer than the slab's room, or `ELIMIT`.

  A recovery's load tells them apart otherwise, as [store-open.md](store-open.md)
  "Refusals" and "Shortages and errors" say: `RETRY` for a shortage, after
  which the store asks for the file again; `CORRUPT` for a range that four
  reads could not bring, each after a wait of the store's
  (`vsr_io_store_wait`); `REFUSED` for a file over the configured limits.
- **Serving**: `NOT_FOUND` as above, or for an open's `ENOENT`. `FAILED`
  for any other open error, a name that does not fit, a refused FILE
  write, or a serve entry still in use. `RETRY` when no engine file slot
  is free.
- **Detach**: `vsr_io_snapshots_close` returns `EBUSY` while work is in
  flight, and the replica's detach returns it in turn.

## Tests

- `tests/unit/snapshot.c` runs two engines over fake executors, a modelled
  network, and a directory model per engine. The directory model keeps
  named files behind registered slots, a flushed shadow per file, durable
  names, and faults and holds per record kind. Each engine runs a real
  store, real links and real streams, and the test plays the engine's
  routing. It covers:
  - capture from the ring, from cold log reads and from the base file;
  - every failure of each half of a capture;
  - SYNC with and without a kept slot, with no file slot free, and racing a
    RELEASE;
  - DROP of unknown ids, under a reader, of the base, and under a store
    cold read of the dropped file (`test_drop_cold_read`);
  - DROP after a lower or empty RESTORE, and recovery on either side of
    the media boundary (`test_lower_restore_crash`);
  - a DROP held until the media reach its revision, its file served
    meanwhile; one given up when the store stops writing, under a reader
    and under a cold read too; and one of a snapshot taken after that;
  - multi-chunk fetches, and every failure status on both sides of a
    library stream;
  - base loads for RESTORE, PUBLISH and recovery, and their failures: those
    that the store waits out (`test_load_again`), also while the replica stops
    (`test_load_stop`), and those that end it;
  - a SNAPSHOT_SYNC that ends `RETRY`, by either half (`test_sync_retry`), and
    the DROP of a lost image before the media reach its revision
    (`test_drop_lost`);
  - a recovery's load through shortages, unreadable ranges and other errors
    at each step (`test_recovery_waits`), and a stop while it waits
    (`test_recovery_stop`);
  - close with work in flight.

  The `test_review_*` cases pin the decisions' corner cases. After every
  step the harness checks invariants 9 and 10, the registry's states
  against the writer and reader, the stream table, and the reserved
  leases.
- `tests/integration/snapshots.c` runs over the simulation with the
  `io_world` oracle:
  - `test_fetch_restore`: capture on members, a learner's fetch, RESTORE
    and INSTALL, and recovery of the anchor's file after a crash;
  - `test_sync_drop`: published files on the medium, and old files
    dropped;
  - `test_replicated_drop`: in replicated mode, an old checkpoint's DROP
    that ends within a flush interval with no further request, and a
    replica stopped right after a PUBLISH that gets to STOPPED as soon;
  - `test_capture_crash`: a crash in a CAPTURE, whose clients file the next
    start unlinks, and a FETCH from the checkpoint before it;
  - `test_corrupt_source`: damaged sources fail the FETCH `FAILED` and
    never fence the learner;
  - `test_image_fault`: a member of three whose application lost or damaged
    its checkpoint's image gets the state from a peer
    ([store-open.md](store-open.md) "The application's image");
  - `test_capture_sync_errors`, `test_fetch_errors`: a member's and a
    learner's snapshots while every sync fails, or the application answers
    `RETRY`, then a RESTORE whose clients file can't be read;
  - `test_prepare_wake`: a base load failed in prepare, for a name that
    does not fit, reaches the core at once.
- `tests/integration/crash_points.c` crashes a replica at each record of
  two checkpoints and the first one's DROP, and a member of three at each
  record of a FETCH up to its INSTALL. In both durability modes the log
  that comes back names a checkpoint with its clients file and the
  application's image on media (invariant 14).

## Known limits

- The capture writer issues one cold read per record
  (open/snapshot-capture-cold-read-per-record).
- It reads file-only records through the current base slot, not the
  capture's own base (open/snapshot-capture-reads-current-base-slot).
- A capture whose caller half fails still moves `last_capture`
  (open/snapshot-failed-capture-last-capture).
- A failed fetch keeps receiving the stream until its END
  (open/snapshot-fetch-no-early-abort).
- A base load's read that reports more bytes than asked is parsed as data
  (open/snapshot-read-longer-than-asked).
- A serve refused while the previous serve of its stream index closes
  answers `FAILED` (open/snapshot-serve-busy-answers-failed).
- A source serves a damaged file raw (open/snapshot-serve-damaged-file-raw).
- There is no public atomic-publish helper
  (open/engine-atomic-publish-helper).
- The pool's reserve does not cover slabs held past their purpose
  (open/engine-pool-reserve-held-slabs).
- A foreign base may lack a record freed under the previous base
  (open/store-foreign-base-uncovered-record).
- The store runs on files only, not block devices
  (open/store-block-devices).
