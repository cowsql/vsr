# The engine checks cache_line_bytes but never uses it

Kind: gap
Affects: `include/vsr-io.h`, `src/io/engine.c`

`vsr_io_options.cache_line_bytes` must be zero or a power of two:
`check_options` in `src/io/engine.c` returns `VSR_EINVAL` otherwise. Nothing
else in `src/io/` reads it. The engine places its metadata tables, and the
replica's, at the natural alignment of their types (`place` in
`src/io/engine.c` and `src/io/replica.c`), not at a cache line. The
options of the same name in `struct vsr_options` and the client's options
are used: they align the core's and the client's layouts, to 64 bytes when
zero.

So a caller that sets the option for the engine changes nothing, and the
engine's hot tables (slots, links, the forwarded ring, the replica table)
may share cache lines with their neighbours.

To close it, either align the engine's and the replica's tables to
`cache_line_bytes` (64 when zero) in the layout plans, as the core does, or
remove the option from `struct vsr_io_options`.
