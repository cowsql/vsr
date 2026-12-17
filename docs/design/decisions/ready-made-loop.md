# `vsr_io_run` is the loop's iteration with hooks, and drops the events the engine refuses

Governs: `src/io/loop.c`, `src/io/engine.c`, `include/vsr-io.h`, `tests/lib/io_world.c`
Formerly: 132

`vsr_io_run` runs the iteration `include/vsr-io.h` documents for a
caller's own loop, with hooks:

- CQEs of the engine's owner tag go to `vsr_io_complete`, others to the
  complete hook.
- Poll, the step hook and submit repeat until the poll returns no op and
  reports no MORE, and the hook adds no event or submit takes none of the
  waiting events.
- Events the engine answers `AGAIN` wait for the next round, whose
  deadline is then now. Events it refuses with `EINVAL` or `ELIMIT` are
  dropped and counted in `events_rejected`; the hook sees no status, and a
  caller that must know runs its own loop. `ELIMIT` is a STREAM_OPEN's
  (open/engine-run-drops-elimit); a client too many gets its REPLY from the
  core (decisions/core-admits-clients).
- It returns `stats.failure` once set, the executor's negative errno from
  `submit_and_wait`, or OK once the engine is closed with no replica
  attached and its prepared batch, the hook's records included, is
  empty.

The data of a forwarded rail op (a STATUS copy, a handshake descriptor)
lives in the ring entry and is valid until the next `vsr_io_complete`,
`vsr_io_poll` or `vsr_io_submit`, in this loop or any other.

Why: The ready-made loop serves callers without their own. A caller that
must tell a refused event from an accepted one needs the statuses and
therefore its own loop. Ring entries are reused by the next producer, and
each of those calls may produce.

Rejected:

- Returning to the caller on every refusal: the hook interface has no
  status channel.
- Copying rail descriptors to caller memory: one more buffer per op kind.
