# `vsr_io_run` is the loop's iteration with hooks, and drops the events the engine refuses after its hook hears them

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
  deadline is then now. Each event it refuses with `EINVAL` or `ELIMIT`
  goes to the `refused` hook with that status, then is dropped and counted
  in `events_rejected`. `ELIMIT` is a STREAM_OPEN's, with no free stream
  or link: its caller learns there to retry. A client too many gets its
  REPLY from the core (decisions/core-admits-clients).
- A submission `submit_and_wait` refuses with a shortage or an environment
  errno (decisions/errno-classes) keeps its records not taken, less the
  `PROVIDE` records that ran, and offers them again, first and alone, after
  one call with no records that waits the engine's backoff. Until they are
  taken the loop neither prepares nor calls the `prepare` hook.
  `stats.waiting` shows an environment errno until a call takes every
  record. A programming errno becomes `stats.failure`.
- It returns `stats.failure` once set, or OK once the engine is closed
  with no replica attached and its prepared batch, the hook's records
  included, is empty.

The data of a forwarded rail op (a STATUS copy, a handshake descriptor)
lives in the ring entry and is valid until the next `vsr_io_complete`,
`vsr_io_poll` or `vsr_io_submit`, in this loop or any other.

Why: The ready-made loop serves callers without their own. A refused event
reaches its caller through the `refused` hook, so a caller needs its own
loop only to keep a refused event for later. A refused submission is
offered again, as include/vsr-io.h tells a caller's own loop to: a record
kept back is only delayed, and a prepare in between would rewrite the
buffers the kept `PROVIDE` record names. Ring entries are reused by the next producer, and
each of those calls may produce.

Rejected:

- Returning to the caller on every refusal: a hook hears it without
  leaving the loop.
- Returning a refused submission's errno: the records not taken were lost,
  and only a programming errno shows a fault the engine can't wait out.
- Copying rail descriptors to caller memory: one more buffer per op kind.
