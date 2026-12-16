# A directory is listed by a record the executor runs itself

Governs: `src/io/uring.c`, `src/sim/disk.c`, `src/sim/exec.c`, `include/vsr-io.h`, `tests/integration/executor_conformance.c`

`VSR_IO_SQE_GETDENTS` reads a directory's entries from a position. Its row
in the executor contract (docs/design/io/uring.md) gives the fields and the
results.

- io_uring has no operation that lists a directory. The ring runs the
  record itself, in `submit_and_wait`: it opens the path, seeks, reads and
  closes, and completes the record through a NOP that carries the result.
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
- The call blocks the loop for one directory read. Only a store that is
  opening lists, and the directory holds a handful of names.

Rejected:

- A system call in the store: the simulation could not serve it.
- An `ops` call beside `submit_and_wait`: a primitive would make it in the
  middle of a step.
- A worker thread in the ring executor: the library starts none.
- A file that records the names: it can be lost or damaged with the files
  it names.
- A subdirectory for each log, so that no name is unknown: the caller owns
  the directory's layout, and the set-aside ones would still need a listing.
