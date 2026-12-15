# A clients file is served only when complete, with its open inside the file-operation bound

Governs: `src/io/snapshot.c`, `src/io/snapshot.h`
Formerly: 108

- A file is served once it is complete, with no CAPTURE outstanding on it
  (a failed caller half discards it), and while it is not being discarded
  or dropped. Otherwise the serve is `NOT_FOUND`. A stopped replica serves
  nothing: its files are `NOT_FOUND` from its STOP on
  (decisions/replica-life-cycle).
- The serve entries are indexed by stream. A stream whose index's
  previous serve has not finished is refused `FAILED`
  (open/snapshot-serve-busy-answers-failed).
- The serve's open is issued from prepare, within the file-operation
  bound. When every file operation is busy it waits, with the retry
  deadline armed. When no engine file slot is free, the serve ends the
  stream `RETRY`.
- An end reported before the open was issued frees the serve and its slot
  at once.
- An end while the open is out closes the slot when the open completes. A
  failed open after the end closes nothing, since the stream's index may
  carry another stream by then.
- At the stream's end the slot is closed and `readers` dropped.

Why: A serve that found no file operation free kept its slot and was never
retried, and an end before its open left it OPENING forever. Both pinned
`readers`: no DROP unlink, and `EBUSY` at close. `vsr_io_streams_handle`
names the index's current occupant, not the ended stream.

Rejected:

- A per-serve fixed slot budget outside the file-operation bound.
- Closing through the handle whatever the stream's state: the index may
  name another stream by then.
