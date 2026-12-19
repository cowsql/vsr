# The engine does the client-table half of every snapshot op and owns its file and id

Governs: `src/io/snapshot.c`, `src/io/snapshot.h`, `include/vsr-io.h`, `src/io/store.c`, `src/io/store.h`
Formerly: 43, 120

A checkpoint has two halves: the library's client table and the
application's image. The engine intercepts the core's snapshot ops, does
the library half in its snapshot module, and forwards the op to the
application for the other. The core's completion follows both halves.

- CAPTURE: the engine generates the snapshot id from its generator
  (decisions/engine-entropy), and the forwarded CAPTURE carries it. The
  module snapshots the client table at the task's sequence, before any
  later STORE, and writes `clients-<id>`.
- SNAPSHOT_SYNC: the module makes `clients-<id>` and its directory entry
  durable (decisions/snapshot-sync-and-drop).
- FETCH: the module pulls `clients-<id>` from the source over a library
  stream, whose request begins with `VSR_IO_LIBRARY_MAGIC` and which the
  source's engine serves itself (decisions/snapshot-serving,
  decisions/snapshot-fetch). A FETCH of an id the module already holds
  transfers nothing, and keeps the file whatever its caller answers.
- DROP: the module unlinks `clients-<id>`.
- A RESTORE with a checkpoint, or a PUBLISH of an id that is neither the
  latest capture nor the current base, waits for its file to be read when
  the replica's role is FULL (decisions/base-files).

The clients file is format 2:

- A header, then the records, each with its own CRC, then a 16-byte
  trailer `{magic, count, crc, reserved}`.
- The trailer's `crc` is the CRC32C of the header, of every record without
  its own CRC, in file order, and of the trailer's magic and count.
- The writer extends that CRC as it stages records. The sequential readers
  (base loads, fetch verification) extend it as they parse.
- The record CRCs serve the readers of one record by offset: the store's
  CLIENT loads, and the capture writer's file-only records.

Why:

- The library owns the client table, so it owns the file and the id.
- Waiting on the rare RESTORE avoids a staging table.
- A record's CRC covers its own bytes only. A record written over another
  of the same length (a neighbour's duplicate, or another client's record
  left in place by a lost or misdirected write), or two swapped records,
  passed every check. A RESTORE then deleted the client whose record was
  replaced, and a request it had completed could run again.
- The record CRCs stay out of the file's CRC. A CRC run over bytes
  followed by their own CRC ends in a constant, the CRC's residue, so a
  digest of the raw file depends only on the record lengths.

Rejected:

- Caller-generated snapshot ids: the library owns the file the id names.
- Staging tables for fetched files: waiting on the rare RESTORE is enough.
- A count and a CRC per record alone: blind to overwritten or swapped
  records (above).
- A digest of the raw bytes: blind, by the residue (above).
- A CRC chained from record to record: breaks the single-record reads.
- Client ids sorted and checked for order: misses a record of another
  file.
