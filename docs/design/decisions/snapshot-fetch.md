# A fetched clients file is verified as it arrives, written in order and renamed only after an OK END

Governs: `src/io/snapshot.c`, `src/io/snapshot.h`, `tests/integration/snapshots.c`, `tests/unit/engine.c`
Formerly: 109, 118, 122, 123

Writing:

- A chunk's bytes are copied into the reader and verified as they arrive:
  the header; every record, bounded by `result_bytes` and by the slab;
  then the file's crc and the trailer's count, with nothing after the
  trailer (decisions/joint-snapshot-ops). A base load, which knows the
  file's size, also bounds each record by the bytes left before the
  trailer.
- The bytes are written to `clients-<id>.tmp` at their offset, one write
  at a time, in arrival order. Each DATA op is completed when its own write
  completes, or all at once once the fetch failed.
- The temporary file is closed and renamed only after the stream's END
  reported `OK` with the reader at its trailer. Otherwise it is unlinked.

Outcomes:

- Received bytes that fail verification complete the FETCH `FAILED`: a
  record CRC, the trailer, the file's crc, a record too long for a slab,
  an END short of the trailer, a chunk out of order or beyond the window,
  or a source's `CORRUPT` END. `CORRUPT` is
  kept for damage to the replica's own files: base loads, its captures,
  recovery.
- A FETCH whose caller fails discards the file only when the op's own
  stream wrote it (`transferred`) and no load has adopted it yet
  (`sequence` 0). A FETCH of an id the module already
  holds transfers nothing and keeps the file whatever its caller answers.

Deadlines:

- An outcome the module decides in its prepare arms the replica's CAPTURE
  deadline at `io->now`, so the loop polls and prepares again at once.
  These are a serve refused for want of a file slot or a name, a SYNC
  failed at a failed directory, a record or a directory whose name does
  not fit, and a capture whose cold read finds the base file (or the log)
  closed.
- A wait for a slab, a slot or a file operation, wherever it happens, arms
  that deadline a millisecond ahead, and keeps arming it while it waits.

Why:

- The window keeps at most `stream_window` chunks pinned, so writing in
  order costs nothing. Completing every queued chunk at the first write's
  completion left holes in a file whose records had verified, and it was
  renamed into place. An END can still report a source failure after the
  last byte.
- `vsr.h`, and `completion_failure` in `core.c`, latch
  `VSR_FAILURE_SNAPSHOT` for `CORRUPT` from any snapshot op, so one damaged
  file at a source failed every replica that fetched it. A FETCH that
  completes `FAILED` or `RETRY` restarts discovery (`finish()` in
  `checkpoint.c`, `restart_selection()` in `transition.c`), which may pick
  another source. The damage is at the source or in transit.
- `docs/vsr-api.md` keeps successful CAPTURE and FETCH objects until DROP,
  and a repeated FETCH shares that hold. A repeated FETCH that failed
  unlinked the file of an earlier one no RESTORE had adopted yet, so a
  later RESTORE of that id was `CORRUPT`.
- The module's prepare runs after the core's poll and the links' prepare,
  so a stream close or core completion it queues is flushed only by the
  next iteration. Without the deadline, a refused serve's END waited for an
  unrelated event, at worst the requester's inactivity timer, and a
  completion waited for the next wake. A wait found in prepare was never
  retried when only the poll armed the deadline.

Rejected:

- Verifying by reading the written file back.
- Renaming when the reader reaches the trailer: the END may still report
  a source failure.
- `CORRUPT` for remote bytes: fences the fetching replica for another's
  disk.
- `RETRY` for bad remote bytes: says the same source may do next time.
- Discarding every unadopted fetched file on a caller failure, or a
  per-id hold count in the module.
- Arming the deadline only from the poll; deciding the prepare's outcomes
  only in the poll (the prepare finds them); an engine rule to prepare
  twice.
