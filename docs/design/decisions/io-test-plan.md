# The I/O layer is tested in layers, its randomized faults drawn from seeds

Governs: `tests/lib/io_world.c`, `tests/lib/faulty_executor.c`, `tests/integration/executor_conformance.c`, `tests/fuzzy/frame.c`, `tests/fuzzy/recovery.c`
Formerly: 46

The I/O layer's tests mirror the core's layers:

- unit tests per module, under `tests/unit`;
- libFuzzer harnesses for the codec's decoders (`tests/fuzzy/frame`,
  `tests/fuzzy/entry`) and for store recovery (`tests/fuzzy/recovery`);
- engine contracts checked end to end through `tests/lib/io_world`: real
  engines, cores and stores on the nodes of one seeded simulated world,
  or on real rings;
- the executor conformance suite over both executors
  (decisions/executor-contract-conformance);
- for real I/O, a seeded fault-injecting wrapper executor,
  `tests/lib/faulty_executor`, which forwards records to any executor,
  rewrites results, shortens plain stream records at submission, delays
  completions and cancels receives, but never alters bytes, so it is safe
  over real files and sockets.

The in-memory host in `tests/lib` and the seeded scheduler in `tests/fuzzy`
remain the core-level layer. The seeded I/O scheduler, `tests/fuzzy/iocluster`,
drives engines the way the core's drives cores
([iocluster.md](../iocluster.md)).

Why: it mirrors the core's layers. A run over the simulation replays from
its seed. Over real rings the wrapper draws its faults from its seed in a
fixed order, so a run repeats its fault rates, though the kernel's timing
does not repeat.

Rejected: real-I/O-only integration tests. They cannot replay a failure and
cannot inject the faults the simulation and the wrapper do.
