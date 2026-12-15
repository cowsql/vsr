# The vectored encoder walks the message again from its start on every emit

Kind: question
Affects: `src/io/codec.c`, `src/io/codec.h`

`vsr_io_encoder_emit` resumes a message by its byte offset alone. Each call
walks the message graph from the envelope and skips the bytes that earlier
calls emitted, before it produces anything new. A message that needs `k`
calls therefore costs `k` walks over its prefix.

A call stops when it runs out of vectors (`VSR_IO_SEND_VECTORS`, 128 per
link), writer room or byte budget. Each payload span of 256 bytes or more
takes a vector of its own, unless it starts where the last vector ends. A
PREPARE of `batch_entries` large commands thus needs about
`batch_entries / 128` calls, and its encoding cost grows with the square
of the batch. Skipping the prefix reads the graph's headers only, never
payload bytes, so the cost stays small while batches stay small.

`struct vsr_io_encoder` has `stage`, `entry` and `span` fields that
nothing reads. `vsr_io_encoder_begin` only zeroes them, and their comment
says so.

Still to choose: whether to keep the offset-only resume and drop the
unused fields, or record the walk position (object, entry, span, offset)
in them so that each call starts where the last one stopped. Measuring the
encoder on the largest batches the limits allow would settle it.
