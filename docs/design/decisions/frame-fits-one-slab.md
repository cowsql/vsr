# A frame fits one slab, and the decoder reads through a boundary-aware cursor

Governs: `src/io/codec.c`, `src/io/cursor.h`, `src/io/cursor.c`, `src/io/replica.c`, `src/io/link.c`
Formerly: 24

A frame fits one pool slab. A link accepts a frame body of up to
`slab_bytes` less the 24-byte frame header. A replica attaches only when
the largest frame its limits allow (`vsr_io_codec_frame_limit`) is at most
`slab_bytes`, so `slab_bytes` bounds the cluster's largest message and,
through the core's `message_bytes`, its largest command.

A frame within one slab is decoded in place: its blobs reach the core as
spans into the slab, and a send that forwards them references the spans of
`VSR_IO_INLINE_BYTES` or more where they are. The store copies them once,
into its tail ring (decisions/tail-ring). A frame that straddles two slabs
of the receive stream is reassembled once into a fresh slab. The decoder
reads through a boundary-aware cursor, which accepts a body in several
pieces with the same decoding code (open/codec-multi-slab-frames).

Why: the first application replicates page diffs or B-tree changes rather
than whole pages, so a cap of a few megabytes is a policy, not an obstacle,
and a pool of a few slabs that size with incremental consumption costs
little memory. Multi-slab bodies would cost slab chains, multi-slab leases
and an exhaustion rule for half-received frames. With the cursor, adding
them would change no public contract.

Rejected: multi-slab bodies, delivered as one span per slab through the
core's scatter-gather blobs. They would remove the size
coupling and the reassembly copy, at the price above.
