# RECOVER of a missing log reports NOT_FOUND at once and creates the log behind it

Governs: `src/io/store.c`, `src/io/store.h`, `tests/regression/held_store_deadline.c`
Formerly: io-design 71, 115

RECOVER of a directory without a `log` completes the RECOVERY load
`NOT_FOUND` at once, then creates the empty log exactly as NEW does.
STOREs issued meanwhile (a warm-up under a join role) are held until the
store is READY.

Creating a log, under any start mode, writes the superblocks and the
first segment's header. The store is READY once that header's write
completed; in FDATASYNC mode, once a flush issued after it completed. A
NEW or JOIN's RECOVERY load completes `NOT_FOUND` at that point. An error
during creation fences the store (decisions/no-split-writes).

An empty log recovers as `NOT_FOUND`, so a later NEW or JOIN over it
proceeds.

Why:

- The core may warm up and STORE right after `NOT_FOUND` under RECOVER
  (`join_role` in `vsr.h`), and a store that created its file lazily on
  the first STORE would hold that STORE anyway.
- A crash before the first SYNC's flush could lose the superblocks or the
  header, leaving a log that recovery calls `CORRUPT` although nothing was
  acknowledged. A crash during the creation itself still can
  (open/store-creation-not-crash-safe).

Rejected:

- Creating the log on the first STORE: that STORE waits for the creation
  all the same.
- Refusing RECOVER without a log: the core recovers a replica with
  nothing on disk through `NOT_FOUND`.
- Treating a log with no valid superblock as empty: it hides a lost
  superblock of a written log.
