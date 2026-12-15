# The log is superblocks, self-contained segment headers and run-checked records

Governs: `src/io/store.c`, `src/io/wire.h`, `src/io/store.h`, `tests/unit/store.c`
Formerly: 34, 116

The log file has three kinds of element.

- Two superblocks, A and B, written alternately, the valid one with the
  greater revision winning. Each holds its revision, the store's
  generation and identity (zero until the IDENTITY change of transaction
  1), its geometry, the start segment to scan from, the run and the
  durable floor (decisions/durable-floor).
  They are written at creation and at recovery, then only once the
  IDENTITY change is packed, when a slot frees, when slots grow, or to
  persist a newer durable floor; never per transaction.
- A header at the start of every segment, holding the store's full
  logical state as of the segment's first record: identity, log bounds,
  hard state with both memberships, the anchor checkpoint with its
  manifest, the client base and the last sequence before the segment. It
  also holds the generation, the segment's number, the durable floor and
  the run it was written in. Hard-state changes travel inside records.
- Records, one per transaction, each carrying its sequence, the store's
  generation, the run, the durable sequence acknowledged when it was
  packed (`flushed`, decisions/durable-floor), and two CRCs, one over the
  header and one over the payload.

The run is a counter incremented at every open and recorded by the
superblock written then (decisions/recovery-flush-and-resume).

A chain of records is valid only while each record is CRC-clean, of the
store's generation, carries the next sequence, and has a run at or above
its predecessor's and its segment header's. Where the run goes up (a record's run above its
predecessor's, or above the start header's for the first record), the
record's `flushed` must also be at least its predecessor's sequence;
otherwise the chain ends before it. Where a record that breaks these rules
ends the chain is set by decisions/recovery-flush-and-resume.

Why:

- Recovery loads one header and replays; it needs no history before the
  start segment.
- The run rule rejects a persisted block of a torn write that survives
  behind a block rewritten by a later run.
- A run begins at a recovery, which made what it recovered durable, so
  every record of the run carries `flushed` at or above the recovered
  sequence and follows a record that recovery recovered. A torn rewrite
  that lost a later run's first block can leave an older run's record
  there, CRC-valid when its bytes in the kept blocks equal the new ones (a
  re-issued transaction of the same shape); the run rule alone accepted
  the later run's next record behind it, a log that never existed. The
  `flushed` check refuses it.
- The durable floor carried in the format makes `CORRUPT` detectable.

Rejected:

- Hard state in the superblock: superblocks are never written per
  transaction, so hard-state changes travel in records and headers.
- Index records: see decisions/recovery-by-full-scan.
- A single CRC: the header's own CRC lets the scanner trust a length
  before it reads the payload.
- A link to the previous record's CRC in every record: a format change,
  where the `flushed` check needs none.
- Rewriting the dead tail before resuming: a torn rewrite could take the
  last valid record with it.
