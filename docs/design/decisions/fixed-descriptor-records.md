# Descriptors are stored in fixed records that size every region

Governs: `src/shapes.h`, `src/core.c`, `src/owned.c`, `src/epochs.c`, `src/protocol.c`, `src/reads.c`, `src/checkpoint.c`, `src/transition.c`, `src/io/codec.c`, `src/io/wire.h`, `src/io/store.c`, `src/io/snapshot.c`

A descriptor that the library keeps is stored in a record of `src/shapes.h`:
the public struct, then inline arrays at their caps
(`decisions/member-and-span-caps`) for its pointers to aim at. There is one
record each for a membership, an epoch, a blob, a checkpoint, a log entry, a
client record and an operation's root.

The same records give every size. An operation's slab, an offer's copies and
a decoder's region are sums of `count * sizeof(record)`, where the counts
come from `struct vsr_limits`. The largest encodings are constants of
`src/io/wire.h`, derived from the caps and the wire structs and checked by
`_Static_assert`. The regions and frame limits add only their runtime terms,
such as `batch_entries` and the byte limits.

Why: nothing in the library allocates, so every region is sized before use.
A size written as a formula beside the code that fills the region must be
kept in step with that code by hand, in each module that does it. A
record's size and its layout can't disagree, the compiler aligns it, and a
copy whose counts passed validation always fits.

Rejected: a bump allocator over a slab whose size is computed from the
options. It packs small graphs tighter, but the slab is still sized for the
largest one, so it saves no memory, and every copy needs a path for running
out of space. Also rejected: one format for memory, wire and disk, with fixed
log slots. One maximum size would then govern every unit, while a typical
command is far smaller than the largest.
