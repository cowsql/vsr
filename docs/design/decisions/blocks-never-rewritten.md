# A block of the live log never gets other bytes than its first

Governs: `src/io/store.c`, `src/io/store.h`, `include/vsr-io.h`, `tests/unit/store.c`
Formerly: 33

Every write of a segment slot starts at a block boundary, covers whole
blocks and pads its last block with a PAD marker; the next write starts at
the next block boundary. Records pack back to back inside a write. So no
write ever gives other bytes to a block that an earlier write of the live
log wrote: a partly filled block stays partly filled, and its remaining bytes are
dead. Recovery relies on this when a chain ends inside a block and
writing resumed after it (decisions/recovery-flush-and-resume).

A block is written again with the same bytes only, when its write failed or
a failed flush may have lost it (decisions/failed-flush-writes-again).

Three kinds of block are written again with other bytes, none of them live: the two
superblock blocks, which are rewritten in place alternately
(decisions/log-format); the blocks after the one holding the end of the
last record a recovery kept; and the blocks of a slot that freed and is reused (decisions/freeing-floor).

Why: a torn rewrite can never damage data already relied on, and the
scanner's rules stay local to one block. A torn rewrite of the same bytes
leaves each sector with the bytes it was to have or with what it had, and
nothing relied on them yet.

Rejected: filling partial blocks in place, where a torn write of the
block could take the records already in it.
