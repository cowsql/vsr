# A caller's FILE stream write may not name one of the engine's file slots

Governs: `src/io/stream.c`, `src/io/stream.h`, `include/vsr-io.h`
Formerly: io-design 103

A caller stream's FILE write that names one of the engine's file slots,
`[file_slot_base, file_slot_base + file_slots)`, is `EINVAL`. A library
stream, the snapshot module's served file, reads an engine slot.

Why: Otherwise a caller's slip would have the engine read its own
descriptors (a link's socket, the store's log, a clients file) with
fixed-file READs and stream the bytes to the peer. `vsr-io.h` already says
the slot is the caller's.

Rejected: Trusting the caller: a slip leaks the engine's files to a peer.
A per-slot owner table: the slot range already tells the owner.
