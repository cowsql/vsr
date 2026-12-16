# A transaction that changes the base file is held until the file is loaded and merged

Governs: `src/io/store.c`, `src/io/store.h`, `src/io/snapshot.c`
Formerly: 80, 113, 121

A RESTORE, or a PUBLISH of a snapshot that is neither the latest capture
nor the current base, is held before packing while its base file loads.
The store wants a file only when the transaction's role is FULL, or for a
FULL replica's recovery (decisions/base-file-at-recovery). A witness's
RESTORE loads nothing.

`base_record` compares each file record with the client's entry by request
number, and stages it there: its number, op and file offset.

- Equal: the two must agree on the op.
- Lower: the file's record is ignored, and the entry is not covered by the
  file.
- No entry: one is inserted, which counts toward `max_clients` from then
  on, since the group already has that client. A full table fails the load.

A staged record changes nothing else. LOADs are answered while the
transaction is held, and they, a capture and the in-flight flag go by the
entry's own record. No prune or sweep deletes an entry with a staged
record. A new `base_begin` drops what was staged, with the entries that
held nothing else.

Then the held transaction packs and applies the base; in recovery
`base_end` applies it (decisions/base-file-at-recovery). Applying uses up
what was staged:

- A staged number greater than the entry's replaces its record with the
  file's, as a file-only version, and clears the in-flight flag.
- An entry whose record the transaction's own CLIENTS change took past the
  staged one keeps it, and is not covered by the file.

- `client_base` becomes the transaction's sequence, lowered below the
  record of any entry the file doesn't cover. So the floor term
  `client_base + 1` (decisions/freeing-floor) never frees a record only
  the log holds.
- A RESTORE deletes the entries the file lacks, except those in flight
  (decisions/admission-in-flight-flag), and rebuilds every client's
  retained entry. A RESTORE with no loaded file (a witness's, or one
  recovery replays before it loads the anchor's file) covers no entry. An
  entry kept for its flag alone has no record and no base offset.
- A PUBLISH of the latest capture applies the capture's offsets without a
  load; the base becomes the capture's sequence, lowered the same way.

The base file is read through `base_slot`, which the snapshot module sets
(decisions/snapshot-base-slot). A base load that fails for a reason that can
pass is made again, from the file's start, with the transaction still held
(decisions/store-waits-for-disk). Any other failure fails the held transaction
with its status and fences. A CLIENT load that needs the base file while none is
open completes `RETRY`. A base file the module can't find is `CORRUPT` whatever the store's current role: a missing file is
never an empty table.

A completed record whose slot was freed under the base is served from the
base file. `record_live` tells: the record's slot no longer holds the
segment it was packed into. A capture reports such a record as the file's
(sequence 0, the base offset). `base_offset` is kept across later CLIENTS
records and is valid only up to the base: a record newer than the base is
never read from the base file.

Why:

- The floor rule `client_base + 1` is safe only when the file covers every
  record at or below the base. A foreign file's sequence means nothing
  locally.
- Packing after the load keeps the log free of a transaction whose file
  never came.
- Until the pack, the store's base is the older file, or none. A file's
  record put in place before it would be one that no base file holds: its
  LOAD would complete `CORRUPT` and fence a healthy replica.
- A RESTORE replaces what the group completed, not what this replica
  admitted: the request is still queued or held by the core, and will be
  indexed or replied to.
- The base term lets a completed record go once the base file holds it.
  A reused slot's ring extents cover its old file range with other bytes,
  so the log copy counts only while the slot is live.
- Reading ENOENT as an empty base whenever the store's hard state was
  WITNESS never served a witness, since the store asks nothing of it. It
  fired only for a witness promoted to FULL by a RESTORE whose file had
  gone: the replica came up FULL with an empty client table, and a request
  it had completed could run again.

Rejected:

- Packing first and completing later: the log could hold a transaction
  whose file never came.
- A staging table.
- Converting entries to file-only records when their slot frees.
- Resetting `base_offset` at every CLIENTS record: the base file still
  holds the older record.
- Checking the held transaction's role in the snapshot module: the store
  already decides it.
