# A simulated crash loses the name changes no directory fsync covers

Governs: `src/sim/disk.c`, `src/sim/sim.h`, `include/vsr-sim.h`, `tests/unit/sim_world.c`

A create, a rename or a removal, of a file or a directory, takes effect
when its record completes. It is at risk until an `FSYNC` of its directory
completes that started after it.

- At a crash each change at risk is kept with probability
  `unsynced_keep_ppm`, the one that written blocks use, and lost otherwise.
  The draws go from the oldest change to the newest. A kept change is
  durable from then on.
- A change is lost, without a draw, when an earlier one it builds on is
  lost. It builds on the earlier changes of the same name, on the creation
  of the directory it is in, and, when it removes or replaces a directory,
  on the changes inside that one.
- A rename is one change. It is kept whole or lost whole, and losing it
  brings back the file it replaced.
- An `FSYNC` of either directory covers a rename between two. A change made
  durable makes the earlier ones it builds on durable.
- An `FSYNC` of a file covers none of its names.
- A lost create frees the file, synced bytes included. A lost removal
  brings the file back with what its blocks keep after the crash.

Why:

- Linux promises a name after a crash only once its directory is fsynced.
  With names that always survived, the simulation passed code that never
  fsynced a directory, or that deleted an old file before the new one's
  name was on media.
- Journaling file systems keep a rename whole and never keep a change
  without the ones it builds on. Independent names otherwise give the
  strongest test: code that needs an order between them must ask for it.

Rejected:

- One journal per disk, of which a crash keeps a prefix: it is what ext4
  does, but it orders unrelated names, and so hides a missing fsync.
- An `FSYNC` of a new file that also keeps its name: ext4 does so,
  `fsync(2)` doesn't promise it.
- A probability of its own for names: no test needs blocks and names lost
  at different rates.
- Counting a removed file's blocks as used until the removal is durable:
  file systems commit and reuse the space when they run out of it.
