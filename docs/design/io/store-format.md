# Store format and recovery

Covers: nothing; [store.md](store.md) covers the store's files and links this doc.
Contract: `include/vsr-io.h`; `docs/vsr-api.md` "Indexed storage"
Tests: `tests/unit/store.c`, `tests/integration/crash_points.c`, `tests/fuzzy/recovery.c`

## Purpose

This doc describes the `log` and `clients-<id>` layouts, log creation and
recovery, and segment reuse. [store-open.md](store-open.md) explains refusals
and damage; [store.md](store.md) covers the tail ring, writes and indexes;
[snapshot.md](snapshot.md) covers client file operations.

Every layout is little-endian. Every structure is a multiple of 8 bytes
and every variable part is padded to 8 with zeros. Two trailing u32 CRCs
break the 8-byte rhythm: a segment header's `length` is 4 more than a
multiple of 8, and a clients-file record is too, so the records after the
first and the trailer can start 4 bytes off an 8-byte boundary. The
structs in `src/io/wire.h` document the layouts and pin their sizes with
`_Static_assert`. The encoders in `src/io/codec.c` write the fields one by
one, and the decoders read them through the cursor, never through a struct
cast, so no offset needs alignment. ENTRY, EPOCH, CHECKPOINT, membership
and blob have the layouts the network uses, which [codec.md](codec.md)
gives; this doc recalls their sizes where a bound needs them. Every CRC is
standard CRC32C (`vsr_io_crc32c`: Castagnoli, initial value and final XOR
`0xFFFFFFFF`) started from 0, except the clients trailer's, which
continues the CRC of the bytes before it.

## Invariants

1. A write never covers a block that holds part of the live log. A write
   starts at a block boundary, covers whole blocks and pads its last block,
   and the next write starts at the next block boundary
   (decisions/blocks-never-rewritten). Three kinds of block are written
   again: the two superblock blocks, which are rewritten in place
   alternately; the blocks after the one holding the end of the last
   record a recovery kept; and the blocks of a slot that freed and is
   reused.
2. A segment header holds the state, as of the segment's first record,
   that the records after it don't rebuild: identity, hard state, anchor,
   client base, log bounds and last sequence. With the anchor's clients
   file, recovery therefore needs nothing written before the start segment
   (decisions/log-format).
3. A chain of records has consecutive sequences and runs that never go
   down. A sequence can occur twice in the file: a run that resumes after
   a recovery writes the next sequence again, and an older run's records
   past it may survive in later blocks. The run and `flushed` rules keep
   those, and a record left in a reused slot, out of the chain
   (decisions/log-format).
4. Every record carries `flushed`, the store's `durable` when it was
   packed: the last sequence a SYNC acknowledged or, in replicated mode, the
   last one on media. The superblocks and segment headers carry a
   `durable_floor`. Recovery takes the log for damaged when its chain ends
   below the greatest of these it finds: in any valid record or header of
   the generation, and in the superblock it takes
   (decisions/durable-floor).
5. Recovery makes the recovered prefix durable before it reports it, and
   writing resumes after the last valid record, never at or below it
   (decisions/recovery-flush-and-resume).
6. A slot frees only when every record in it is below the freeing floor.
   It is reused only once a superblock written after the free is on media
   (decisions/freeing-floor).
7. A clients file is written once and never modified. Its trailer's CRC
   binds each record to the file and to its place in it
   (decisions/joint-snapshot-ops).

## The log file

```
 file `log` in the replica's directory
 ┌──────────────┬──────────────┬─────────────────┬─────────────────┬─────┐
 │ superblock A │ superblock B │ slot 0          │ slot 1          │ ... │
 │ block 0      │ block 1      │ segment_bytes   │ segment_bytes   │     │
 └──────────────┴──────────────┴─────────────────┴─────────────────┴─────┘
 slot:    [header: header_blocks blocks][records and PADs ...][not written]
 write:   |record|record|record|PAD..|   whole blocks, from a block boundary
 record:  |header 48|change[count], 24 each|payloads|zeros to a multiple of 8|
```

- **Geometry.** `block_bytes` is a power of two of at least 512 (4096
  recommended). `segment_bytes` is a nonzero multiple of it (64 MiB
  recommended). Nothing defaults either. Slot `i`
  starts at byte `2 × block_bytes + i × segment_bytes`.
- **Header size.** `header_blocks` is `vsr_io_codec_segment_limit`, the
  largest header the core limits allow, rounded up to whole blocks:
  `80 + 32 + 64 + E + (32 + E + 8 + pad8(manifest_bytes)) + 4`, with `E`
  as in "The record limit". Every slot reserves that many blocks for its
  header.
- **Checks.** `vsr_io_store_check` requires `segments ≥ 2` and
  `max_segments ≥ segments`. The largest record must fit in a slot after
  its header and in one pool slab less two blocks
  (decisions/max-record-bytes). `segment_bytes + 2 × block_bytes` must fit
  in 32 bits, the executor's length.
- **Slots.** The file holds `(size − 2 × block_bytes) / segment_bytes`
  slots. Creation allocates `segments` of them. Growth adds one slot at a
  time by FALLOCATE, up to `max_segments`, and then writes a superblock
  naming it (decisions/files-only-store). Either is made again when it fails
  ([store.md](store.md) "Failed operations of a running store").
- **Segments.** Segments are numbered from 1 and a number is never reused.
  The next number is one above the greatest the store has seen. A segment
  occupies one slot, and a freed slot takes a later segment.
- **Sealing.** A record never crosses a slot. When the next record does not
  fit in the bytes the slot has left, counting the padding a ring wrap
  would add, the segment is sealed: its last block is padded and the next
  segment opens in a free slot. The rest of a sealed slot keeps whatever it
  held, which is zeros in a fresh file or bytes from the slot's earlier use.
- **Header writes.** A segment's header is packed into the ring at a block
  boundary when the segment opens, and it is written as a write of its
  own. No record of the segment is written before that write completes.

## Superblock

`struct vsr_io_wire_superblock` is 104 bytes. Copy A sits at the start of
block 0 and copy B at the start of block 1. The rest of each block is zero.

| Offset | Field | Bytes | Meaning |
| --- | --- | --- | --- |
| 0 | `magic` | 4 | `0x31425353`, "SSB1" |
| 4 | `format` | 4 | `VSR_IO_STORE_FORMAT`, 3 (`include/vsr-io.h`) |
| 8 | `generation` | 8 | Random and nonzero, drawn at creation (`vsr_io_engine_random`); every header and record carries it |
| 16 | `revision` | 8 | Superblock write counter, 1 at creation |
| 24 | `cluster_hi` | 8 | The identity; zero until the IDENTITY change |
| 32 | `cluster_lo` | 8 | |
| 40 | `replica` | 8 | |
| 48 | `durability` | 4 | |
| 52 | `block_bytes` | 4 | The geometry |
| 56 | `segment_bytes` | 8 | |
| 64 | `header_blocks` | 4 | |
| 68 | `slots` | 4 | Slots in the file when written |
| 72 | `start_segment` | 8 | Number of the oldest live segment |
| 80 | `start_slot` | 4 | Its slot |
| 84 | `run` | 4 | The run, counting opens of the store |
| 88 | `durable_floor` | 8 | The store's `durable` when the write was issued |
| 96 | `crc` | 4 | Over bytes [0, 96) |
| 100 | `reserved` | 4 | Zero |

Recovery picks the valid copy with the greater revision. Magic and CRC
identify even an older format: it is refused, not replayed or set aside.
Format 3 also requires zero `reserved` and block padding. The superblock
points to the start segment; it does not carry the hard state.

**Creation** writes both copies in one write of two blocks: revision 1,
run 1, start segment 1 in slot 0, `slots` equal to `segments`, floor 0 and
a zero identity.

Every later write goes to the copy the previous write did not use, so the
first one after creation goes to A. It carries the next revision, the
file's current slot count, the current start segment and the store's
`durable`. The store writes a superblock:

- at recovery, with `run` one above the recovered superblock's (see
  "Recovery", step 9);
- once it packs the IDENTITY change of transaction 1, so that the
  superblock carries the identity;
- after a growth's FALLOCATE, naming the new slot;
- after a slot frees, naming the new start segment (see "Freeing");
- for the idle floor (decisions/durable-floor): `flush_interval_ns` (100 ms
  when zero) after `durable` rises above the floor last written, if no
  record was packed since its last rise;
- after a failed flush, when one was written since the last good flush: the
  new one goes into the same copy, since the other copy is the one on media
  (decisions/failed-flush-writes-again).

A superblock write that failed goes out again with the same bytes, into the
same copy. The store never writes a superblock per transaction.

**The run.** `vsr_io_store_open` starts at run 1, which creation writes.
Recovery takes the recovered superblock's run plus one and writes that
before the first record of the new run. Every segment header and record
carries the run of the open that wrote it.

## Segment header

`struct vsr_io_wire_segment` is an 80-byte fixed part at the start of the
slot. The state follows it, then a CRC.

| Offset | Field | Bytes | Meaning |
| --- | --- | --- | --- |
| 0 | `magic` | 4 | `0x31474553`, "SEG1" |
| 4 | `format` | 4 | `VSR_IO_STORE_FORMAT` |
| 8 | `generation` | 8 | The superblock's |
| 16 | `segment` | 8 | Segment number, from 1 |
| 24 | `length` | 4 | Meaningful bytes from the start, the CRC included |
| 28 | `flags` | 4 | `VSR_IO_SEGMENT_STATE` 1, `VSR_IO_SEGMENT_ANCHOR` 2 |
| 32 | `run` | 4 | The run that wrote the header |
| 36 | `reserved` | 4 | Zero |
| 40 | `last_sequence` | 8 | Last sequence packed before the segment; 0 in a fresh store |
| 48 | `durable_floor` | 8 | The store's `durable` when the segment opened |
| 56 | `client_base` | 8 | Sequence at which the anchor's clients file is the client base; 0 when none |
| 64 | `log_begin` | 8 | The log bounds; both 0 until a change names an op |
| 72 | `log_end` | 8 | |

When STATE is set, the fixed part is followed by:

1. `vsr_io_wire_identity`, 32 bytes: `cluster_hi`, `cluster_lo` and
   `replica` (u64 each), then u32 `durability` and a zero u32.
2. `vsr_io_wire_hard_state` (64 bytes): u64 `view`, `last_normal_view`,
   `committed`, `promised`, `survived`; u32 `state`, `role`, `recovery_owed`,
   `origin`, `partial`, zero `reserved`.
3. The hard state's EPOCH: a 16-byte header, then the current membership
   and, when the header's flag says so, the previous one. A membership is
   16 bytes plus 16 per member.
4. When ANCHOR is set, the anchor's CHECKPOINT: a 32-byte header (id, op,
   view), its EPOCH, then the manifest as a blob (an 8-byte size, then the
   bytes padded to 8).

A u32 CRC over bytes [0, `length` − 4) follows. The bytes from `length` to
the end of the header blocks are zero.

STATE is set once transaction 1 has given the store its identity and a
hard state. ANCHOR is set once a checkpoint has been published or restored
(a nonzero anchor id). A fresh store's first segment has STATE clear.

A header is not valid (`vsr_io_codec_get_segment`) when:

- its magic or format is wrong, or its CRC fails;
- it has ANCHOR without STATE, another flag bit, or a nonzero `reserved`;
- its `length` is below 84 or above the header blocks;
- a byte after `length` is nonzero;
- its state does not decode, or leaves bytes before the CRC. One that only
  a core limit keeps from decoding is told apart (`VSR_ELIMIT`).

Recovery also requires the superblock's generation and a nonzero segment
number.

## Record

A record holds one transaction. `struct vsr_io_wire_record` is 48 bytes:

| Offset | Field | Bytes | Meaning |
| --- | --- | --- | --- |
| 0 | `magic` | 4 | `0x31434552`, "REC1" |
| 4 | `length` | 4 | Total bytes, the header included, a multiple of 8 |
| 8 | `sequence` | 8 | The transaction's sequence |
| 16 | `generation` | 8 | The superblock's |
| 24 | `flushed` | 8 | The store's `durable` when the record was packed (decisions/durable-floor) |
| 32 | `count` | 4 | Change descriptors, 1 to `VSR_MAX_STORE_CHANGES` (8) |
| 36 | `run` | 4 | The run that packed the record |
| 40 | `payload_crc` | 4 | Over bytes [48, `length`) |
| 44 | `header_crc` | 4 | Over bytes [0, 44) |

The header is followed by `count` descriptors, each a 24-byte
`struct vsr_io_wire_change`:

- u32 `type`, from `enum vsr_change_type`;
- u32 `count`;
- u64 `first`;
- u32 `offset`, counted from the record's start;
- u32 `length`, the payload's bytes.

The payloads follow in descriptor order, back to back from the end of the
descriptors. Zeros then pad the record to a multiple of 8.

| Change (type) | `count` | Payload |
| --- | --- | --- |
| APPEND (0) | entries, at least 1 | `count` ENTRY objects as on the wire, with no ENTRIES header |
| TRUNCATE (1), TRIM (6) | 0 | None; `first` names the op |
| CLIENTS (2) | records, at least 1 | `count` client records, each followed by its result bytes padded to 8 |
| HARD_STATE (3) | 1 | the same 64-byte hard state as in the segment header, then its EPOCH |
| PUBLISH_CHECKPOINT (4), RESTORE_CHECKPOINT (5) | 1 | CHECKPOINT, with its EPOCH and manifest blob |
| IDENTITY (7) | 1 | `vsr_io_wire_identity`, in transaction 1 only |

A client record, `struct vsr_io_wire_client_record`, is 40 bytes:
`client_hi`, `client_lo`, `number` and `op` (u64 each), then i32 `code`
and u32 `length`, the count of result bytes that follow before their
padding. A clients file repeats these bytes (see "Clients file").

**Reading a record.** `vsr_io_codec_get_record` and
`vsr_io_codec_check_record` read a record; the store's `record_changes`
reads its descriptors through `vsr_io_codec_get_change`.

- The header is accepted only when its CRC is good, `count` is 1 to 8,
  and `length` is a multiple of 8 and at least `48 + 24 × count`. Its own
  CRC lets the scanner trust `length` before it reads the payload. A
  `length` above the record limit below is told apart (`VSR_ELIMIT`).
- A descriptor must have the shape its type requires: the `count` in the
  table, and a payload exactly when `length` is nonzero. Its offset must
  be a multiple of 8 and at least 48, and its length a multiple of 8. Each
  payload must lie between the end of the descriptors and the end of the
  record.
- Payloads are found through their descriptors. The payload CRC covers the
  gaps between payloads and the tail padding, but nothing reads those
  bytes, so they are not checked for zero.

**The record limit.** `vsr_io_codec_record_limit` is the largest record a
transaction within the core limits can produce. It is computed with
checked arithmetic, padded to 8, and must fit in 32 bits. With
`M = 16 + 16 × members` for the largest membership and `E = 16 + 2 × M`
for the largest EPOCH, it is:

```
48 + 8 × 24
+ batch_entries × (56 + M) + message_bytes          APPEND
+ batch_entries × (40 + pad8(result_bytes))         CLIENTS
+ 64 + E                                            HARD_STATE
+ 2 × (32 + E + 8 + pad8(manifest_bytes))           PUBLISH, RESTORE
+ 32                                                IDENTITY
```

An entry's largest body is a membership. The other bodies are smaller: a
blob header with up to 7 bytes of padding (15), whose bytes count in
`message_bytes`, or an 8-byte check-epoch. `vsr_io_codec_record_bytes`
refuses a larger transaction with `ELIMIT`. No core within its limits
produces one. If a STORE does, it fails `FAILED` and the store fences.

**PAD.** `struct vsr_io_wire_pad` is 8 bytes: magic `0x31444150` ("PAD1"),
then a u32 `length`. The length is the number of bytes to the block's end,
the header included, at least 8 and a multiple of 8. A PAD fills the rest
of a block after the last record of a write, before a segment's header and
at a ring wrap. Records, headers and blocks are all multiples of 8, so a
block never ends with 1 to 7 spare bytes. No CRC covers a PAD's length, so
recovery accepts a PAD only when its length runs exactly to the block's
end.

## Clients file

A checkpoint's `clients-<id>` file holds client records, not hard state
(decisions/client-table-files). Its 32 lowercase hex digits are `hi` then
`lo` (`vsr_io_codec_clients_name`; `VSR_IO_CLIENTS_NAME_BYTES` is 41
including the NUL).

```
 |header 64|record|record|...|trailer 16|
 record:  |client record 40|result bytes, zeros to a multiple of 8|u32 crc|
```

The header, `struct vsr_io_wire_clients_header`, is 64 bytes:

| Offset | Field | Bytes | Meaning |
| --- | --- | --- | --- |
| 0 | `magic` | 4 | `0x31544C43`, "CLT1" |
| 4 | `format` | 4 | `VSR_IO_CLIENTS_FORMAT`, 2 |
| 8 | `cluster_hi` | 8 | The cluster |
| 16 | `cluster_lo` | 8 | |
| 24 | `snapshot_hi` | 8 | The file's snapshot id |
| 32 | `snapshot_lo` | 8 | |
| 40 | `op` | 8 | The captured checkpoint's op |
| 48 | `sequence` | 8 | The CAPTURE task's `sequence`, the client revision it captures |
| 56 | `count` | 4 | Records in the file |
| 60 | `crc` | 4 | Over bytes [0, 60) |

**Records.** A record is a `vsr_io_wire_client_record` (the 40 bytes of a
CLIENTS payload), its result bytes padded to 8 with zeros, then a u32 CRC
over the record and its padded bytes. The file has one record for each
client with a completed record, in client-table order.

**Trailer.** `struct vsr_io_wire_clients_trailer` is 16 bytes: `magic`
("CLT1"), `count` (the records written, equal to the header's), `crc` and
a zero `reserved`. The `crc` is a single CRC32C run over three things in
order:

1. the whole 64-byte header, its CRC included;
2. each record's bytes without the record's own CRC, in file order;
3. the trailer's `magic` and `count`.

A record's own CRC lets the store read one record by its offset, for a
CLIENT load or for a capture that copies a record only the base file
holds. The trailer's CRC binds every record to this file and to its place
in it. The record CRCs stay out of the trailer's: a CRC run over bytes
followed by their own CRC ends in a constant whatever the bytes
(decisions/joint-snapshot-ops).

**Writing.** The snapshot module writes the file at CAPTURE. It creates
the file with `O_CREAT | O_EXCL` and writes it once, sequentially, from a
pool slab. It never modifies the file afterwards, and it unlinks the file
at DROP.

- A record that a live log record holds is copied from that record's
  CLIENTS payload: from the ring when hot, otherwise read from the log.
- A record that only the base file holds is copied from the current base
  file. That covers a record whose slot freed under the client base and a
  record the base file's merge put in the table.
- The store keeps each record's offset in the new file
  (`vsr_io_store_capture_offset`).
- A source record that fails its checks (CRC, client, number) fails the
  capture `CORRUPT`, a failed read or write `FAILED`. A discard job then
  unlinks the partial file.

A FETCH writes `clients-<id>.tmp` (`O_CREAT | O_TRUNC`), checks it as it
streams in, and renames it to `clients-<id>`. A fetch that fails unlinks
the `.tmp` file.

**On media.** A clients file and its name are synced before the PUBLISH or
RESTORE that names it is written. The file is unlinked only once the log
on media no longer needs it (decisions/checkpoint-media-order). Whatever
revision a crash brings back, the file its anchor names is whole.

**Reading.** A base load or a fetch reads the file in order and checks
each part:

- The header must have the right magic, format and CRC. It must name this
  snapshot and this cluster, and at most `max_clients` records. No reader
  checks its `op` or `sequence`.
- A record's `length` must be at most `result_bytes`. When the file's size
  is known (a load, not a fetch), the record's whole extent must fit in the
  bytes left before the trailer. Only then does the reader wait for the
  record's bytes. It checks their CRC before it decodes the fixed part
  (`vsr_io_codec_skip_client_record`) over exactly those bytes, so no
  length makes it read past what it holds.
- The trailer must have the right magic, a zero `reserved`, the right CRC
  and the header's count, and no byte may follow it.

A failed check is `CORRUPT`, and so is a file shorter than its size. A fetch
reports `CORRUPT` as `FAILED`, because the damage is the source's
(decisions/snapshot-fetch). A file that a base load wants but cannot find
is `CORRUPT`, never an empty table (decisions/base-files). A recovery tells
more than `max_clients` records, or a result longer than `result_bytes`,
from damage: [store-open.md](store-open.md) "Refusals".

## Recovery

Recovery rebuilds every index by scanning the log, which holds no index
records (decisions/recovery-by-full-scan).

`vsr_io_store_open` first opens the replica's directory, then `log`, each
with an OPENAT into an engine file slot. The log's flags are `O_RDWR`,
plus `O_DIRECT` when `direct_io` is set and `O_DSYNC` in DSYNC mode. Each
step below is one executor record.
`prepare_recovery` issues them one at a time and passes straight through
the stages that need no I/O (`enum recovery_stage`).
[store-open.md](store-open.md) has the rest of an open: what it lists and
moves, and how it judges a failed operation. "Damaged" and "refused" below
have its meaning.

**Creation.** A missing log (`ENOENT`) is created, and so is a new one after
a damaged log is set aside. Under RECOVER the RECOVERY load completes
`NOT_FOUND` before the creation, and the STOREs of a warm-up are held until
the store is READY. Under NEW and JOIN the load completes `NOT_FOUND`
when the store is READY (decisions/recover-missing-log). Creation makes
the log under the name `log.tmp`, so that `log` is never half a log
(decisions/log-created-aside). It runs in this order:

1. OPENAT of `log.tmp` with `O_CREAT | O_TRUNC` and the flags above.
2. FALLOCATE, one slot at a time up to `segments`; the first also covers
   the two superblock blocks.
3. Both superblocks, in one write.
4. The first segment's header in slot 0, with STATE clear.
5. In both sync modes, an FSYNC of the file once the header's write is
   over.
6. RENAMEAT of `log.tmp` to `log`.
7. An FSYNC of the directory. (Its own name is the application's to make
   durable.)

The store is then READY. A shortage or a lack of room starts the creation
again at step 1, and from step 6 on repeats the step; any other error fences
it with `FAILED`.

**Recovery** of an existing log runs the same steps under every start mode:

1. **Size.** STATX gives the file's size. The `struct statx` lands in the
   ring, which is scratch until the store is READY.
2. **Superblocks.** READ the start of the file into the ring, as much as
   [store-open.md](store-open.md) "Refusals" says, and keep the valid copy
   with the greater revision. A log that it says was written under other
   options, or that has more slots than `max_segments`, is refused. The log
   is damaged when:
   - no copy is valid;
   - `start_segment`, `generation` or `slots` is zero;
   - the file has fewer slots than the superblock names, or `start_slot`
     is outside the file.

   The slot count is the file's. A growth that crashed between its
   FALLOCATE and its superblock leaves one more slot than the superblock
   names; its header is not valid, so the slot is free. The run becomes the
   superblock's plus one, its `durable_floor` starts the floor F, and the
   next superblock write goes to the other copy.
3. **Headers.** For every slot, READ its header blocks into a pool slab,
   decoding the state into the ring as scratch. A valid header of the
   store's generation, with a nonzero number, makes the slot a candidate:
   its number, `last_sequence` and run go into the segment table, and its
   `durable_floor` raises F. Any other slot is free. The next segment
   number is one above the greatest seen. The log is refused when only a
   limit keeps the header of a segment from the start on from decoding.
   Once every header is read, the start slot must hold a valid header of
   the start segment, or the log is damaged.
4. **Start state.** The start header gives the store its identity and hard
   state (when STATE is set) and its anchor (when ANCHOR is set). The
   anchor's id is also the client base's id. The header also gives
   `log_begin`, `log_end` and `client_base`. The last sequence becomes the
   header's `last_sequence` and the current run the header's run. Deep
   copies go into the store's state region. Invalid restart fields or a
   report outside the start log's bounds make the log damaged.
5. **Chain.** Scan the start slot's data in reads of one slab, rounded down
   to whole blocks and cut at the slot's end. At each position:
   - A PAD is accepted only when its length runs exactly to the block's
     end, and the scan skips it.
   - A record counts as valid when the codec accepts its header, its
     payload CRC is good and its generation is the store's. Every valid
     record raises F by its `flushed`, whether or not the chain takes it.
   - The chain takes a valid record when three rules hold
     (decisions/log-format). Its sequence is the last plus one. Its run is
     at least the current run, which is the last record's run, raised by a
     successor header's run. If its run is above the last record's (above
     the start header's, for the first record), its `flushed` is at least
     the last sequence.
   - A header with a good CRC and a length above the record limit counts by
     itself: the log is refused when the chain would take the record.
     Otherwise its `flushed` raises F, and the sweep goes on behind it.
   - Under NEW and JOIN the log is refused at the first record the chain
     takes, or before when the start header has a `last_sequence`.
   - A record the chain takes goes to the indexes through `index_apply`,
     the function a STORE uses (decisions/index-apply). The log is damaged
     when valid bytes contradict it, and refused when an index is full.
     This includes a decreasing `promised` or a restart report outside the
     resulting log's bounds, checked after all changes. An APPEND of held
     entries fills in an op whose older record was in a freed slot; the
     clients' retained entries are then rebuilt in op order.
   - After each such record the store names no older revision. It clears the
     op ring below `log_begin` and drops the versions, as a RECLAIM of the
     record's sequence would (decisions/truncate-waits-for-versions). Ops
     truncated or trimmed long ago, in a segment not yet freed, thus take no
     room from the records after them.
   - A record that straddles the end of the chunk is read again from its
     block, when that makes progress and the slot has the bytes.
   - Anything else at the position is first read once more from its block
     (`retried`, `retry_offset`). That includes zero fill, a foreign magic,
     a bad header or payload, and a record the chain does not take. Only a
     second verdict at the same position counts.
   - A verdict inside a block ends only that block. The rest of the block
     is swept, and the chain resumes at the next block boundary
     (decisions/recovery-flush-and-resume). A verdict at a block boundary
     ends the chain's walk of this slot, and the rest of the slot is
     swept.
   - A sweep looks for a PAD or a record at every 8-byte-aligned position.
     It skips a valid PAD or record whole. Every valid record raises F,
     whatever its sequence or run.
6. **Successor.** At the end of a slot's data, the chain moves to a
   successor (decisions/recovery-successor-rule). The candidates are the
   unvisited headers whose `last_sequence` is the last replayed sequence
   and whose run is at least the current run. The one with the greatest
   number wins, its run raises the current run, and step 5 scans it. When
   there is none, every slot not yet visited is swept from its data on,
   whether it is a candidate or a free slot.
7. **Verdicts.** The log is refused when it has more than `max_entries`
   ops, or when a limit keeps the core from starting from the recovered row
   (`vsr_validate_recovered`). It is damaged in any of these cases:
   - the core could not start from the row for another reason: a log with
     records but no identity or hard state, for one;
   - the last replayed sequence is below F (decisions/durable-floor);
   - the superblock carries a nonzero identity that differs from the
     replayed one;
   - some op of `[log_begin, log_end)` has no replayed entry
     (decisions/durable-floor).

   Two kinds of slot then free, except the slot holding the last record:
   unvisited candidates (stale headers), and visited segments whose last
   sequence is not below the recovered one (abandoned successors). The
   rest of the chain is SEALED. The segment holding the last record, or
   the start segment when there is none, is OPEN at the block after that
   record. `readable`, `written`, `flushed` and `durable` all become the
   recovered sequence. The ring starts empty with one extent at that
   resume offset, and the RECLAIM floor is 0.
8. **Base file.** When the log has records, the role is FULL and the
   anchor id is nonzero, the application first installs its image
   ([store-open.md](store-open.md) "The application's image"). Then the
   store wants the anchor's clients file as the base at `client_base`
   (`base_wanted`, kind RECOVERY). The snapshot module loads it through
   `base_begin`, one `base_record` per record and `base_end`, then calls
   `base_resume` (decisions/base-file-at-recovery). Each file record merges
   into the client table by request number:
   - greater: the file's record replaces the entry's, as a file-only
     record at its file offset;
   - equal: the ops must agree, or the file is damaged; the entry also
     points at the file;
   - lower: the log's record stays, and the file does not cover the entry.

   `client_base` is lowered below the record of any entry the file does
   not cover (decisions/base-files), and every client's retained entry is
   rebuilt. The log is damaged when the file is damaged or missing, and
   refused when the table is full. A WITNESS loads no file.

   During the replay itself, a CLIENTS record updates the table whatever
   its sequence. A RESTORE deletes every entry but those in flight and
   makes its id the base at its own sequence. A PUBLISH of an id other than
   the current base makes that id the base at its own sequence.
9. **Durable.** In FDATASYNC mode the log is flushed first, because the
   records read may still be only in the page cache. Then the superblock
   is written with the new run, the file's slot count, the unchanged start
   segment and `durable_floor` equal to the recovered sequence. In
   FDATASYNC mode it is flushed again, so the new run is on media before
   any record carries it (decisions/recovery-flush-and-resume). Under
   RECOVER the strays are then unlinked (decisions/stray-store-files).
   Last, in both modes, an FSYNC of the directory puts the log's name on
   media, which the process that created it may not have done
   (decisions/log-created-aside).
10. **Ready.** The store becomes READY. The RECOVERY load completes
    `NOT_FOUND` when the log has no records. Otherwise it completes with
    `vsr_recovered{identity, sequence, log_begin, log_end, hard, anchor or
    NULL}`, built as deep copies in a lease region
    (decisions/recovered-row-deep-copy). Bounds that are still 0 are
    reported as 1, the core's empty log at genesis.

While a recovery read is in flight, `vsr_io_store_close` returns `EBUSY`.
A fence during recovery releases the slab when that read completes.

## Freeing

**The floor.** `vsr_io_store_free_floor` is the minimum of these terms:

- the least sequence of the ops from `retained_begin` that have an entry, or
  `readable + 1` when there is none (decisions/retained-begin). Past the
  last op an APPEND stored again, sequences rise, so the first one ends it;
- the `appended` sequence of every version a TRUNCATE replaced and the
  store still keeps;
- `reclaimed`, the RECLAIM revision as far as it applies;
- `client_base_floor + 1`, only while `clients_sequence`, the sequence of the
  last CLIENTS change, is above `client_base_floor`: with none above it, the
  base file holds every client's record;
- `capture_floor`: while a capture runs, the oldest sequence among the log
  records it copies.

Two of the terms count as of the sequence on media, which is `flushed`, or
`written` in DSYNC mode (decisions/freeing-floor):

- A RECLAIM applies as far as that sequence, and the rest applies as
  flushes or O_DSYNC writes advance it (`reclaim_apply`).
- `client_base_floor` is the client base as of that sequence. A change of
  base above it waits in `client_base_pending`, except that a change that
  lowers the base lowers the term at once.

**A slot frees** (`vsr_io_store_free_segments`) when all of these hold:

- it is SEALED and its `last_sequence` is below the floor;
- every byte packed into it is written;
- no queued LOAD of the log, hot or cold, reads from it.

The store tries to free slots when a STORE needs one, at every poll, and
whenever `reclaim_apply` runs: at a RECLAIM, a flush's completion and an O_DSYNC
write's completion. A freed slot's extents die, so
`vsr_io_store_hot` no longer answers for its file range. The start segment
becomes the live segment with the smallest number, and a superblock write
becomes due.

**Reuse.** A freed slot can be reused only once a superblock written after
the free is on media:

- The slot is FREEING until a superblock write issued after the free
  completes. A slot freed while a write was out waits for the next one.
- In FDATASYNC mode it is then FLUSHING, until a flush issued after that
  completion completes. The store asks for that flush itself, without
  waiting for a SYNC's target, and a flush already in flight at the
  completion does not count. When the flush fails, the superblock may be
  lost: the slot is FREEING again, and waits for the one written again.
- With O_DSYNC the slot is FREE when the write completes.

**A STORE that needs a slot** tries each of these in turn:

1. Free slots.
2. Grow the file by one slot.
3. Hold, while anything under way can free a slot (`slot_coming`): a growth,
   a slot that is FREEING or FLUSHING, a floor term that waits for the media,
   or a capture, a queued load or unwritten bytes that keep a SEALED slot no
   revision needs. For a floor term, when `written > flushed`, it asks for a
   flush.

When none of these can help, the STORE fails `FAILED` and the store fences. In
normal work none comes to that: the store keeps room for a checkpoint, and grows
ahead of need ([store-room.md](store-room.md)).

## Edges

- **[store.md](store.md).** The tail ring, the write pipeline and the
  indexes produce these bytes: when a segment seals and opens, how writes
  are cut, and how `index_apply` reads a record's changes.
- **[codec.md](codec.md).** The codec owns the structs, the encoders
  (`vsr_io_codec_put_record`, `_put_pad`, `_put_superblock`,
  `_put_segment` and the clients-file encoders), the decoders, and the
  record and header limits. ENTRY, EPOCH and CHECKPOINT have the network's
  layouts.
- **[snapshot.md](snapshot.md).** The snapshot module creates, writes,
  syncs, fetches, serves and unlinks the clients files. It feeds a base
  file to the store through `base_begin`, `base_record`, `base_end` and
  `base_resume`. It copies log records into a capture through
  `vsr_io_store_hot` and the log's file slot.
- **The core.** It takes the RECOVERY load's row and its sequence as its
  durable prefix, and rejects a row it cannot start from
  (`docs/vsr-api.md` "Indexed storage").
- **The executor.** The store reaches its files only through executor
  records (OPENAT, STATX, FALLOCATE, READ, WRITE, FSYNC, RENAMEAT), whose
  lengths are 32 bits.

## Failure handling

- **During an open**, [store-open.md](store-open.md) says what each failure
  does: "Refusals", "Damage" and "Shortages and errors".
- **A failed write, flush or growth** once the store is READY is made again
  until it succeeds ([store.md](store.md) "Failed operations of a
  running store"). A short superblock write is a failed one like a negative one.
- **A torn tail** is not an error. A bad record above F ends the chain,
  and the transactions in it were never acknowledged durable.

## Tests

- `tests/unit/store.c` drives the store over an in-memory disk model. The
  model checks O_DIRECT alignment, asserts that no segment block is
  given other bytes, and can tear or lose writes and invert a byte a read
  returns. It knows the names `log` and `log.tmp`, and which of them are on
  media.
  - Creation: `test_create` (the records and their order, in both sync
    modes), `test_create_failures` (each record failed in turn with an
    error that is no shortage), `test_create_crash` (a crash after each
    record issued and completed, losing what no flush covers, with the name
    changes kept and lost), `test_create_leftover` (a `log.tmp` of an earlier crash) and
    `test_recover_missing`.
  - Opening: `test_open_existing`, `test_create_two_slots`,
    `test_open_no_slot`, and the directory's FSYNC that ends every recovery
    (`test_recover_names`, `test_recover_unsynced_name`).
  - Failed operations of an open: `test_open_shortages`,
    `test_open_delays`, `test_open_unreadable`, `test_open_errors`,
    `test_open_stop` and `test_open_base_retry`.
  - Superblock writes: `test_growth`, `test_idle_superblock`,
    `test_state_headers`, and the `test_short_superblock_*` cases.
  - Freeing: `test_free_segments`, `test_freeing_flush`,
    `test_reclaim_media`, `test_review_freeing_dirty`,
    `test_freeing_flush_again`, `test_store_waits_for_slot`.
  - Recovery: `test_recover_prefixes` (every prefix of a scripted log with
    segments, wraps, growth and freeing, compared with the pre-crash
    indexes, then more STOREs and a second recovery), `test_recover_torn`,
    `test_recover_floor`, `test_replicated_damage` (the floor without a
    SYNC), `test_recover_stale`, `test_recover_superblocks`,
    `test_recover_reread`, `test_recover_modes` and `test_recover_splice`.
    The `test_review_*` cases add crashes during recovery, unreplayed ops, scan gaps, the successor rules, header
    floors and short files. `test_recover_restart_hard` checks the fields
    from a record and from the start header after that record's slot frees.
    Bad promise, survival bound and partial flag tests check both live
    STORE and recovery.
- `tests/fuzzy/recovery.c` runs the same harness's random walk under
  libFuzzer. It builds logs through STOREs, SYNCs, RECLAIMs, LOADs, writes,
  flushes and growths that fail, and crashes with torn writes, lost blocks or
  flipped bytes. It compares each
  recovery's verdict with an independent reading of the raw image.
- `tests/integration/crash_points.c` crashes a real replica at every
  record of its engine, creation, checkpoints and a fetch included. Each
  time the log is absent or recovers, with the checkpoint it names whole.
  [store-open.md](store-open.md) "Tests" has its starts over damaged files.
- `tests/unit/codec.c` covers the encoders and decoders of these layouts,
  and `tests/unit/snapshot.c` covers the clients file's writer and readers.

## Known limits

- Recovery reads every slot of the file, not just the live data
  (open/store-recovery-reads-whole-log).
- The log is a file, never a block device (open/store-block-devices).
- A foreign base file may lack a record freed under the previous base
  (open/store-foreign-base-uncovered-record).
- The client-table merge compares an equal request number by its op only
  (open/store-client-equal-number-op-only).
- A RECLAIM far ahead of the SYNCs is flushed for only once the log has no
  room (open/store-reclaim-flush-cadence).
- A member that can't take a checkpoint or move its tail stores a hard state
  for each view it goes to, and so fills its log if its group changes views
  often enough meanwhile. It calls for none itself while it can't read
  (decisions/stuck-disk-stands-aside), and one cut off goes at most one view on
  (decisions/view-called-by-quorum).
- Media corruption of the last flushed records, before their floor reaches
  the media, reads as a torn tail (the residual of decisions/durable-floor).
