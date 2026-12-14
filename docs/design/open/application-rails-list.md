# The no-callbacks record leaves LINK_WANTED out of the engine's rails

Kind: doc
Affects: `docs/design/decisions/no-application-callbacks.md`

decisions/no-application-callbacks says the engine forwards "its own rails
(`HANDSHAKE`, `STREAM_*`, `STATUS`)". `enum vsr_io_op_kind` in
`include/vsr-io.h` has one more rail, `VSR_IO_OP_LINK_WANTED`. It is
informational, and asks the caller to dial a caller-dialed node
(decisions/authorization-and-dial).

The record belongs to the area that covers `include/vsr-io.h`. Writing
the list as "`HANDSHAKE`, `STREAM_*`, `STATUS`, `LINK_WANTED`" would close
it.
