# A written block of the log is never rewritten

Governs: `src/io/store.c`, `src/io/store.h`, `include/vsr-io.h`, `tests/unit/store.c`
Formerly: io-design 33

Every write of the log starts at a block boundary, covers whole blocks
and pads its last block with a PAD marker; the next write starts at the
next block boundary. Records pack back to back inside a write. So no
write ever covers a block that an earlier write of the live log wrote: a
partly filled block stays partly filled, and its remaining bytes are
dead. Recovery relies on this when a chain ends inside a block and
writing resumed after it (decisions/recovery-flush-and-resume).

Why: a torn rewrite can never damage data already relied on, and the
scanner's rules stay local to one block.

Rejected: filling partial blocks in place, where a torn write of the
block could take the records already in it.
