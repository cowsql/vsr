# A frame must fit one slab

Kind: gap
Affects: `src/io/codec.c`, `src/io/link.c`, `src/io/replica.c`

The largest frame a link accepts is `slab_bytes` (`links.frame_limit`).
Reassembly copies a frame that straddles two slabs into a single fresh slab
(decisions/held-runs). For the same reason, attaching a replica fails with
`ELIMIT` when the largest frame its limits allow
(`vsr_io_codec_frame_limit`) is larger than `slab_bytes`
(decisions/frame-fits-one-slab). A replica's limits must keep every message
within one slab, which in practice caps a transaction's size.

To close it: deliver a frame body that spans several slabs as one span per
slab, with reassembly and the decoder walking a list of slabs. Do this once
a transaction cap is no longer acceptable.
