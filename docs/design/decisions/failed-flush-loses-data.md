# A simulated flush that fails loses the data it should have written

Governs: `src/sim/disk.c`, `src/sim/sim.h`, `include/vsr-sim.h`, `tests/unit/sim_world.c`

An `FSYNC` of a file that completes with an error loses every block written
before it started and not durable when it completes.

- Reads still return the written bytes.
- No other `FSYNC` makes them durable: not a later one that succeeds, nor one
  that was already in flight.
- A crash always reverts them to their durable copy, whatever
  `unsynced_keep_ppm` says, and draws nothing for them.
- A block written again, even in part, is an ordinary unsynced block, whole.
  The next good `FSYNC` covers it. So is one written after the failed `FSYNC`
  started.
- A failed `FSYNC` of a directory loses no name. The names stay at risk, and
  a later one covers them.

Why:

- After a failed fsync Linux marks the pages clean, though they never reached
  the disk. A later fsync has nothing to write and succeeds, so its success
  proves nothing about them. Only a new write makes the pages dirty again.
- A simulation that left the data to the next `FSYNC` would pass code that
  only repeats the flush, and such code loses data on a real host.
- Reads must not show the loss: on a real host the page cache hides it until
  the pages are dropped.

Rejected:

- Reverting the blocks at once: it would show code a loss that a real host
  hides from it.
- Keeping lost blocks at a crash with `unsynced_keep_ppm`: at 1000000, the
  rate many tests use, a wrong retry would then pass.
- A fault of its own for it: every failed flush may lose its data on Linux, so
  code must never count on the other outcome.
- Losing names too: they go through the journal, and a journaling file system
  whose journal fails stops taking writes instead.
