# The engine kernel dispatches link deadlines, leaves slots to the link module, and counts timers armed in completions from the next poll

Governs: `src/io/engine.c`, `src/io/engine.h`, `src/io/deadline.c`, `src/io/deadline.h`, `src/io/loop.c`, `src/io/link.c`, `tests/unit/deadline.c`, `tests/integration/streams.c`
Formerly: 74, 137

- The poll's deadline drain dispatches LINK and DIAL entries to
  `vsr_io_links_deadline(kind, index, now)`, before `vsr_io_links_poll`.
- The link module consumes and frees its own slots after `vsr_io_complete`
  resolved them: `vsr_io_slots_consumed`, or `vsr_io_slots_free` for a
  zero-copy send refused before the kernel took it.
- Completions carry no clock. A decision taken at a completion uses
  `io->now`, the last poll's time, but a timer a module arms while the
  engine processes completions counts from the next poll's time: an
  accepted link's handshake timeout, a link's idle timer at establishment,
  a stream's inactivity at a frame or send, a redial's backoff, a snapshot
  step's retry. `vsr_io_complete` marks the deadlines it arms, and the
  next `vsr_io_poll` or `vsr_io_prepare`, whichever comes first, moves
  them by the time its clock is past `io->now` and clears the marks
  (`vsr_io_deadlines_rebase` through `vsr_io_engine_advance`). A call
  whose clock is not past `io->now` clears the marks without moving them.
- The engine kernel has no install helper. A link takes its raw
  descriptor over with a `FILES_UPDATE` record from prepare
  (decisions/link-descriptor-takeover).

Why: The deadline set is drained by the engine (decisions/deadline-set),
so each kind needs a dispatch target. A completion's MORE and NOTIF
semantics are the module's to interpret, so the module frees its own
slots. Completions are processed before the poll, and an engine with
nothing to time sleeps without a deadline, so its `io->now` can be any
age: a stream to an engine idle longer than `handshake_timeout_ns` had its
accepted link's handshake timer armed already past, and the next poll
closed the link `ETIMEDOUT` before the request was read (RETRY at the
requester, no SERVE at the source; `test_idle_source` in
`tests/integration/streams.c`). An attached replica's core deadlines keep
a busy engine's clock within a heartbeat, which hid it.

Rejected:

- An engine helper wrapping the executor's synchronous `update_file` for
  the takeover: it is an executor call from the primitives
  (decisions/pure-engine-primitives); the record's round trip is rare.
- A `now` argument to `vsr_io_complete`: a public contract change for
  every loop.
- Arming in the modules' polls instead: every module changes, and the
  timer is still a poll late.
- Reading the executor's clock in `vsr_io_complete`: the primitives make
  no executor call (decisions/pure-engine-primitives).
