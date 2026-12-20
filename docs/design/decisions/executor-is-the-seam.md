# Submission and completion records are the seam

Governs: `include/vsr-io.h`, `src/io/loop.c`, `src/io/uring.c`, `include/vsr-sim.h`
Formerly: 1

The library owns neither a loop nor a ring. The caller passes time and
completion records into the engine and takes submission records and a deadline
out. The four primitives are `vsr_io_complete`, `vsr_io_poll`, `vsr_io_submit`
and `vsr_io_prepare` (decisions/pure-engine-primitives). The seed is an input
to init. Only init, deinit, attach and detach call the registrar, to install or
remove buffer regions and provided-buffer rings.

On Linux the caller reserves space for the whole engine batch, translates it
in order with `vsr_io_ring_prep` and publishes it together. Other users of the
same ring can place work between batches, not inside them. A short enter that
stops between chains leaves entries for the next enter; one that splits a
linked chain cuts its dependency. Its remaining entries must not be submitted
as they stand. The caller routes completions by owner and translates the
engine's with `vsr_io_ring_cqe`. It owns submission errors, waits, wakeups and
the final drain before freeing any memory the kernel might access.

The simulation executes the same records without any SQ or CQ mappings. Its
executor interface in `vsr-sim.h` drives a simulated node; a Linux driver in
the tests implements that interface to exercise the same workloads on a ring.

Why: a deterministic planner needs to describe work, not to choose how the
application submits it or when a thread sleeps. Records let applications
share a ring without implementing a virtual ring or entering a library loop.
They also give the simulation the very inputs and outputs used on Linux.

Rejected: a library ring with a hooked loop, or asking applications to
implement a table of executor methods over a ring they already manage. Both
duplicate choices the caller must make for its other I/O.
