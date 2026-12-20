# Submission and completion records are the seam

Governs: `include/vsr-io.h`, `src/io/loop.c`, `src/io/uring.c`, `include/vsr-sim.h`
Formerly: 1

The library owns neither a loop nor a ring. The caller passes time and
completion records into the engine and takes submission records and a deadline
out. The four primitives are `vsr_io_complete`, `vsr_io_poll`, `vsr_io_submit`
and `vsr_io_prepare` (decisions/pure-engine-primitives). Init copies the
caller's `vsr_io_options.seed[4]`; the caller supplies fresh entropy where
freshness matters. Only init, deinit, attach and detach call the registrar's
`update_buffer` and `buffer_ring` operations. The engine never calls a record
executor.

On Linux the caller reserves space for the whole engine batch, translates it
in order with `vsr_io_ring_prep` and publishes it together. Other users of the
same ring can place work between batches, not inside them. A short enter that
stops between chains leaves entries for the next enter; one that splits a
linked chain cuts its dependency. The severed suffix must not be submitted
as it stands. SQPOLL depends on whole-chain publication; a wake-only enter
is not an SQE consumption count. The caller routes completions by owner and
translates the engine's with `vsr_io_ring_cqe`. It owns submission errors,
waits, wakeups and the final drain before freeing any memory the kernel
might access. Neither a fatal split nor asynchronous close proves that
memory is safe to reclaim.

`vsr_io_ring_registrar` packages the kit's registration operations;
`vsr_sim_registrar` binds the same operations to a simulated node incarnation.
The simulation executes the same records without SQ or CQ mappings. The
executor interface in `vsr-sim.h` drives simulated nodes and lets the tests run
the same workloads through their own Linux driver, `tests/lib/uring_executor`.

Why: a deterministic planner needs to describe work, not to choose how the
application submits it or when a thread sleeps. Records let applications
share a ring without implementing a virtual ring or entering a library loop.
They also give the simulation the very inputs and outputs used on Linux.

Rejected: a library ring with a hooked loop, or asking applications to
implement a table of executor methods over a ring they already manage. Both
duplicate choices the caller must make for its other I/O.
