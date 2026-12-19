# A STORE completes when its record is packed and indexed; only SYNC waits for the disk

Governs: `src/io/store.c`, `src/io/store.h`
Formerly: 15

A STORE completes as soon as its record is packed into the tail ring and
indexed, before its write is issued. That is the contract's
readable-not-durable. Only a SYNC waits for the writes and a flush.

A STORE never waits for its own write. It is held only when the store
can't take its record yet:

- the record would overwrite ring bytes not on media, or unwritten bytes
  exceed `write_behind_bytes` (decisions/tail-ring);
- it needs a segment slot that is not free yet (decisions/freeing-floor);
- its TRUNCATE removes more ops than the versions table has free rows
  (decisions/truncate-waits-for-versions);
- it is a RESTORE or foreign PUBLISH of a FULL replica waiting for its
  base file (decisions/base-files);
- the log is still being created (decisions/recover-missing-log);
- an earlier STORE is held.

Those holds are the only times a STORE waits on storage. While the disk is
full or fails, the first one lasts until it works again
(decisions/store-waits-for-disk).

Why: readable-not-durable is what the core's STORE asks for. In replicated
mode this keeps a flush off the ordinary PREPARE_OK path. The core asks
for SYNC at handoff fences separately (decisions/few-records-are-flushed).

Rejected: a STORE that waits for its write. It puts the disk on every
STORE's path and gives the core nothing it needs.
