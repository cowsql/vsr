# The store has one write path: records packed by copy into the ring, O_DIRECT by default

Governs: `src/io/store.c`, `include/vsr-io.h`
Formerly: io-design 16

The store packs every record by copy into its block-aligned, registered
tail ring, and every write is issued from there (decisions/tail-ring).
The log file is opened with O_DIRECT by default (`direct_io`). A buffered
file uses the same path.

The copy costs memory bandwidth on entry bodies, far below NVMe write
bandwidth. It buys aligned, batched writes with no page cache, and the
ring doubles as the read cache.

Why: O_DIRECT needs block-aligned iovecs, and TCP lands bytes at arbitrary
slab offsets. The default mode needs the copy anyway, and one path means
fewer bugs.

Rejected: a second, gather-from-slabs write path for buffered mode. It
would save the copy only where the default can't, and doubles the write
code.
