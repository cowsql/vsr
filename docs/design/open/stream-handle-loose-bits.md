# Stream handles are checked only for index and generation

Kind: gap
Affects: `src/io/stream.c`

`stream_resolve` reads a handle's index (bits 0..15) and generation (bits
32..61) and ignores everything else. The bits in between, and the kind
bits at the top, can hold anything. A SERVE op id is therefore accepted as
its stream's handle. This is harmless, since index and generation still
name exactly one stream, but a malformed handle is not refused.

To close it: refuse handles with nonzero bits outside the index and
generation.
