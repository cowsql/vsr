# Link descriptors are raw until a chained FILES_UPDATE takes them into an engine slot

Governs: `src/io/link.c`, `src/io/link.h`, `src/io/engine.c`, `src/io/engine.h`, `src/io/replica.c`, `src/io/snapshot.c`, `tests/unit/link.c`, `tests/unit/snapshot.c`, `tests/unit/stream.c`
Formerly: 72, 135

A link's descriptor is raw until the link takes it over, then an engine
file slot.

- A dialed link issues `SOCKET`, then `CONNECT` on the raw descriptor.
- A listener runs plain single-shot `ACCEPT`s, one at a time
  (decisions/one-accept-at-a-time), which yield raw descriptors. The
  listener's own socket is `DIRECT` into an explicit engine slot: one
  chain per listen address, `SOCKET`, `SETSOCKOPT` on Internet sockets
  (decisions/listener-address-reuse), `BIND`, `LISTEN` and the first
  `ACCEPT`, LINKed with `SKIP_SUCCESS` on all but the last; it ends at
  `LISTEN` when the `ACCEPT` cannot be armed in that setup.
- `vsr_io_adopt` brings a raw descriptor.

The takeover is a `FILES_UPDATE` record installing the raw descriptor into
a fresh engine slot, LINKed to a `CLOSE` of the raw descriptor with
`SKIP_SUCCESS`, on the link's connect slot, emitted from prepare. It
follows the `CONNECT` or `ACCEPT` completion in `TRUSTED` mode, the
caller's OK `HANDSHAKE` completion in `EXTERNAL` mode, and the adopt. The
link issues nothing else until it completes, a round trip per takeover. An
adopted link with flags 0 and an `EXTERNAL` link establish at that
completion. A failure closes the link like any other: its raw descriptor
is still its own, and the slot, which may hold the file, is given back.
Every later record of the link is `FIXED_FILE` on the slot, and a `CLOSE`
frees it.

In `EXTERNAL` mode the dialer sends the preamble, and the acceptor reads
exactly its eight bytes on the raw descriptor before the `HANDSHAKE` op is
emitted, so the caller's protocol starts after the magic on an otherwise
untouched stream.

Listener state lives in a fixed table of `VSR_IO_LISTENERS_MAX` (8)
entries; `vsr_io_layout` refuses more listen addresses with `ELIMIT`.

An engine file slot given back while it may hold a file
(`vsr_io_engine_slot_clear`: a failed takeover's slot, the snapshot
module's dropped slots, the log's and the directory's at detach) is emptied by a `FILES_UPDATE`
of -1 from the engine's next prepare, and returns to the free list when
that record succeeds, so no new file lands in it first. A failed one is made
again after the engine's backoff, or stops the engine for a programming
errno (decisions/errno-classes). The closing engine waits for these records
and their retries. The engine kernel has no install helper
(decisions/engine-kernel-for-links).

Why:

- Both executors allocate a `SLOT_ALLOC` descriptor from the whole file
  table, so a `DIRECT` accept would land in the caller's slots.
- The `EXTERNAL` caller needs a raw descriptor to run TLS on, and adopt
  already delivers one, so one install path serves dial, accept and adopt.
- `listen_count` is not a limit, so the layout cannot size the listener
  table.
- The engine's primitives make no executor call
  (decisions/pure-engine-primitives), so the install is a record.
- The kernel's `FILES_UPDATE` takes its own reference and leaves the
  descriptor open, so the raw close must follow the install; the chain
  orders the two without a second round trip.
- The fault wrapper never faults a chain, so a faulted install cannot close
  a descriptor the link still owns.

Rejected:

- `DIRECT` accepts with `SLOT_ALLOC`: they land in the caller's slots.
- A registered allocation range in the executor contract: a contract
  change for both executors, where raw descriptors need none.
- Per-listener memory in the layout: `listen_count` is not a limit.
- `update_file` called from the planners: it breaks
  decisions/pure-engine-primitives.
- A second record after the install's completion for the raw close: another
  round trip.
- Relying on in-batch ordering between the install and the slot's first
  use: nothing orders records in a batch but a chain.
