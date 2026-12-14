# The application owns its own disk files

Governs: `include/vsr-io.h`, `src/io/store.c`
Formerly: io-design 11

The application keeps its state, snapshot images included, in files of its
own, separate from the store, and does its file I/O through its own executor
records. The store format holds no application state. A checkpoint has two
halves: the library owns the envelope and the client table, the application
owns the image and its durability. In the simulation the application's files
live on the same virtual disks as the store, so its snapshots and their
durability are covered by the same faults.

Why: it is the simplest arrangement, and it keeps the store format free of
application state.

Rejected: a reserved partition for application state inside the store file.
It would put application state into the store format.
