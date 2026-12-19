# Store client bases

Covers: nothing; [store.md](store.md) covers the store's files and links this doc.
Contract: `include/vsr-io.h`; `docs/vsr-api.md` "Indexed storage"
Tests: `tests/unit/store.c`, `tests/unit/snapshot.c`, `tests/integration/crash_points.c`

A client base holds the completed results that recovery needs in addition to
those still in the log. This page describes how the store uses it and lays out
its file. See [store-format.md](store-format.md) for the log and recovery.

## Clients, captures and base files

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
  client's entry (decisions/base-files), where no LOAD sees it. A RESTORE's
  records are compared only with other staged records, not the live table:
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

  A RESTORE replaces the table with the staged records, even if a request
  number in the file equals or is below the live one. Without a file it
  leaves no completed records. The new client base is at the RESTORE's
  sequence, which covers all the replaced records for the freeing floor
  only once it is on media. Other base changes merge by request number,
  replacing a record of a lower number with a file-only record (sequence
  0, the file offset). They lower `client_base` below the records the file
  doesn't cover (decisions/base-files).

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
RESTORE that names it is written. An empty RESTORE needs no file. In a
running store, changing the base does not unlink the previous file: its
DROP waits until the revision it names is on media
(decisions/checkpoint-media-order). Whatever revision a crash brings back,
the file its anchor names is whole. Recovery removes stray clients files
only after the recovered prefix is on media.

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
