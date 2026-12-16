# Recovery makes its prefix durable, then resumes after the last valid block

Governs: `src/io/store.c`, `src/io/store.h`, `src/io/wire.h`, `tests/unit/store.c`
Formerly: 89, 110

Recovery ends by making the recovered prefix durable and resuming the log
right after it:

- In FDATASYNC mode, recovery flushes the log before it writes the
  superblock naming `run + 1` and `durable_floor` equal to the recovered
  sequence, and flushes that superblock before the store is READY.
- `durable` starts at the recovered sequence, so a SYNC at or below it
  completes at once.
- Writing resumes at the block after the last valid record, in the
  segment holding it, with the tail ring empty. No block at or below the
  recovered prefix is ever written again (decisions/blocks-never-rewritten):
  the flushed floor starts at the resume point
  (decisions/failed-flush-writes-again).

Because writing resumes there, a record that ends the chain inside a
block ends only that block, at this recovery and at every later one. The
bytes after the last valid record of a block are dead, since writing
resumed at the block after it. Recovery sweeps them for floors
(decisions/durable-floor) and continues at the next block boundary with a
record of the next sequence and a run at or above the last one found.
Only a verdict at a block boundary ends the chain's walk of a segment;
decisions/recovery-successor-rule says where the chain goes on.

Every record of the new run carries `flushed` at or above the recovered
sequence, so where the run goes up it passes the `flushed` rule of
decisions/log-format, while an older run's record left behind a torn
rewrite fails it.

Why:

- The core takes the recovered sequence as its durable prefix, and after
  a process crash the records read back may still be in the page cache.
- The run rule of decisions/log-format rejects a torn write's persisted
  block only when the run that rewrote the block before it is itself on
  media, hence the superblock flush before READY.
- Resuming after the prefix never rewrites a block below it. The head of
  a record torn at the following block, or a PAD whose uncovered length
  was damaged, then stays behind the last valid record forever; a scan
  that stopped there would never see the records written after the
  recovery and, once their floor is on media, would report the log
  `CORRUPT`.

Rejected:

- Reporting the recovered sequence durable without a flush: a crash could
  still lose it from the page cache.
- Resuming in a fresh segment, which skipping the dead bytes of one
  block makes needless.
- Rewriting the last valid block with a PAD: a torn rewrite could take the
  last valid record with it.
