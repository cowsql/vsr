# Directory listing is a record the host runs before submission

Governs: `src/io/uring.c`, `tests/lib/uring_executor.c`, `src/sim/disk.c`, `src/sim/exec.c`, `include/vsr-io.h`, `tests/integration/executor_conformance.c`

`VSR_IO_SQE_GETDENTS` reads a directory's entries from a position. Its row
in the executor contract (docs/design/io/uring.md) gives the fields and the
results.

- io_uring has no operation that lists a directory. `vsr_io_ring_prep`
  opens the path, seeks, reads and closes, then leaves a NOP carrying the
  result. On Linux this blocks the caller in prep, not in an engine
  primitive or a kernel SQE. The Linux test driver calls prep for a
  standalone listing in `submit_and_wait`.
- The simulation lists its tree, as a path record with a latency.
- The record names the directory by path, like OPENAT, so no registered slot
  and no descriptor is held between two reads.
- A caller that changes the directory while it lists it starts again at
  position 0 until one whole pass finds nothing left to change. A position
  is not promised to survive a rename or an unlink.

Why:

- A store has to find files whose names it doesn't know: clients files that
  no snapshot names, and files set aside under a random suffix.
- The store plans records and makes no system call
  (decisions/pure-engine-primitives). A listing made any other way would
  escape the simulation, its crashes and its faults.
- The call blocks the loop for one directory read. A store lists only while
  opening, either at startup or when another replica is attached later.

Rejected:

- A system call in the store: the simulation could not serve it.
- An `ops` call beside `submit_and_wait`: a primitive would make it in the
  middle of a step.
- A worker thread in the kit: the library starts none.
- A file that records the names: it can be lost or damaged with the files
  it names.
- A subdirectory for each log, so that no name is unknown: the caller owns
  the directory's layout, and the set-aside ones would still need a listing.
