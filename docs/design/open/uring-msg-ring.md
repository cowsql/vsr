# No MSG_RING operation for cross-engine completions

Kind: gap
Affects: `include/vsr-io.h`, `src/io/uring.c`, `src/sim/exec.c`

Engines share nothing, one per thread. Traffic between two engines on one
machine is an executor wake plus a queue the application keeps
(decisions/cross-engine-wakeup). The executor has no record that posts a
completion into another ring, as io_uring's `MSG_RING` does, so every
cross-engine message costs a wake and a queue.

A `MSG_RING` record in the executor contract would close it, served by the
ring and modelled by the simulation. No engine needs it yet.
