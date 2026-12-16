# RECOVER of a missing log reports NOT_FOUND before it creates the log

Governs: `src/io/store.c`, `src/io/store.h`, `tests/regression/held_store_deadline.c`
Formerly: 71, 115

RECOVER of a directory without a `log` sets aside the clients files that an
earlier log left, if there are any (decisions/damage-is-a-lost-disk). It then
completes the RECOVERY load `NOT_FOUND`, and creates the empty log exactly as
NEW does (decisions/log-created-aside). A damaged log takes the same way once
it is set aside. STOREs issued meanwhile (a warm-up under a join role) are
held until the store is READY.

A NEW or JOIN's RECOVERY load completes `NOT_FOUND` when the store is
READY. A creation waits for memory, descriptors and room
(decisions/an-open-waits-for-resources); another error fences the store
(decisions/no-split-writes).

An empty log recovers as `NOT_FOUND`, so a later NEW or JOIN over it
proceeds, unless an earlier store left other files beside it
(decisions/stray-store-files). A `log.tmp` without a `log` is a missing log.

Why:

- The core may warm up and STORE right after `NOT_FOUND` under RECOVER
  (`join_role` in `vsr.h`), and a store that created its file lazily on
  the first STORE would hold that STORE anyway.
- The core can find its group and begin to recover while the new log waits
  for room.
- A crash during the creation acknowledged nothing, so the next start finds
  no log, or an empty one, and goes on.

Rejected:

- Creating the log on the first STORE: that STORE waits for the creation
  all the same.
- Refusing RECOVER without a log: the core recovers a replica with
  nothing on disk through `NOT_FOUND`.
- Writing a new log over one with no valid superblock: it destroys what is
  left of a written log.
