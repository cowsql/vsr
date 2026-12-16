# RECOVER of a missing log reports NOT_FOUND at once and creates the log behind it

Governs: `src/io/store.c`, `src/io/store.h`, `tests/regression/held_store_deadline.c`
Formerly: 71, 115

RECOVER of a directory without a `log` completes the RECOVERY load
`NOT_FOUND` at once, then creates the empty log exactly as NEW does
(decisions/log-created-aside). STOREs issued meanwhile (a warm-up under a
join role) are held until the store is READY.

A NEW or JOIN's RECOVERY load completes `NOT_FOUND` when the store is
READY. An error during creation fences the store
(decisions/no-split-writes).

An empty log recovers as `NOT_FOUND`, so a later NEW or JOIN over it
proceeds. A `log.tmp` without a `log` is a missing log.

Why:

- The core may warm up and STORE right after `NOT_FOUND` under RECOVER
  (`join_role` in `vsr.h`), and a store that created its file lazily on
  the first STORE would hold that STORE anyway.
- A crash during the creation acknowledged nothing, so the next start finds
  no log, or an empty one, and goes on.

Rejected:

- Creating the log on the first STORE: that STORE waits for the creation
  all the same.
- Refusing RECOVER without a log: the core recovers a replica with
  nothing on disk through `NOT_FOUND`.
- Treating a log with no valid superblock as empty: it hides a lost
  superblock of a written log.
