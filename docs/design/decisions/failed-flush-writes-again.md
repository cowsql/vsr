# After a failed flush everything since the last good one is written again

Governs: `src/io/store.c`, `src/io/store.h`, `tests/unit/store.c`

In FDATASYNC mode, when a flush of a READY store fails for a reason that can
pass (decisions/store-waits-for-disk):

- `written` goes back to `flushed`, and no write, superblock or flush is
  issued until the writes that are out completed.
- Then, after the delay, every byte above the **flushed floor** goes out
  again from the tail ring, to the same blocks. The floor is the ring offset
  up to which a flush that succeeded covers everything: a flush covers the
  written prefix at its issue.
- If a superblock was written since the last good flush, one is written again,
  with the state of now, into the copy the last one went to. A slot that
  waited for that flush (`FLUSHING`) is `FREEING` again.
- The next flush is issued once all of that is written. Until it succeeds no
  SYNC that the failed one was for completes.

So the ring keeps every byte above the flushed floor (decisions/tail-ring),
and a cold read takes only bytes below it from the file.

The bytes written again are cut into writes of the usual bound
(decisions/no-split-writes); the records of one that was cut count as written
with its last part. An extent that lost its beginning in the ring no longer
says that it starts with its segment's header, since it may be issued again
from there. A segment whose header is written again keeps its phase.

In DSYNC mode there is no flush, and a write that completed is on media.

Why:

- After an fsync that failed, Linux marks the pages it was to write clean,
  and may drop them. A later fsync then succeeds and says nothing of them. A
  store that only flushed again would acknowledge bytes the disk never got.
- The writes that are out when the flush fails may complete before or after
  the kernel gave the pages up. Waiting for them, and writing their bytes
  again too, needs no guess, and no two writes are ever out for one block.
- The other superblock copy may be the only good one, so the new one must not
  go there. The failed copy's content is unknown, and nothing relies on it.
- A reused slot needs its superblock on media (decisions/freeing-floor), and
  the failed flush may have dropped it.

Rejected:

- Flushing again without writing: above.
- Failing the store, so that a restart reads back what is on the disk: a disk
  that is full for a minute would cost a replica, and the page cache can still
  show the restart what never reached the disk
  (open/store-buffered-recovery-trusts-page-cache).
- Remembering which writes completed before the flush was issued, to write only
  those again: the writes out at that moment are few, and the pages of one
  that completed after may be dropped too.
- Keeping a copy of unflushed bytes beside the ring: the ring has them, and
  room for them only costs flushes that come sooner.
