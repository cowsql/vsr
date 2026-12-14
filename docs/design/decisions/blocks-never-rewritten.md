# A block of the live log is never rewritten

Governs: `src/io/store.c`, `src/io/store.h`, `include/vsr-io.h`, `tests/unit/store.c`
Formerly: io-design 33

Every write of a segment slot starts at a block boundary, covers whole
blocks and pads its last block with a PAD marker; the next write starts at
the next block boundary. Records pack back to back inside a write. So no
write ever covers a block that an earlier write of the live log wrote: a
partly filled block stays partly filled, and its remaining bytes are
dead. Recovery relies on this when a chain ends inside a block and
writing resumed after it (decisions/recovery-flush-and-resume).

Three kinds of block are written again, none of them live: the two
superblock blocks, which are rewritten in place alternately
(decisions/log-format); the blocks after the one holding the end of the
last record a recovery kept; and the blocks of a slot that freed and is reused (decisions/freeing-floor).

Why: a torn rewrite can never damage data already relied on, and the
scanner's rules stay local to one block.

Rejected: filling partial blocks in place, where a torn write of the
block could take the records already in it.
