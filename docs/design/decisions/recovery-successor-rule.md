# Recovery follows the newest header that names the last replayed sequence

Governs: `src/io/store.c`, `src/io/store.h`, `tests/unit/store.c`
Formerly: 48

After replaying a segment, recovery continues in the segment with the
greatest number among those whose header names the last replayed
sequence (as the last sequence before the segment) with a run at or above
the current one.

- A header the chain never visits is stale: its slot is free.
- An abandoned successor, a header naming the last sequence with no
  record behind it, frees its slot like a stale one.
- The chain's walk of a segment ends at the segment's end or at the first
  bad range judged twice (a range is read once more before it is judged
  bad) at a block boundary; inside a block a bad record ends only that
  block (decisions/recovery-flush-and-resume). The chain then goes on in
  the successor, and ends when there is none. The run and `flushed` rules
  a record must pass are those of decisions/log-format.
- Where the chain ends is not where the scan for the durable floor ends:
  the rest of the slot and every slot the chain never visited are swept
  for floors. A valid record found there only raises the floor; only a
  record the chain replays is checked against the log
  (decisions/durable-floor).

Why: stale headers of torn segments, and abandoned successors, are told
apart from the live successor by what they name, without rewriting them.

Rejected: zeroing stale headers at recovery, a rewrite the successor rule
makes needless.
