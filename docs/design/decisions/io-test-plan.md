# The I/O layer is tested in layers, every randomized failure replaying from its seed

Governs: `tests/lib/io_world.c`, `tests/lib/faulty_executor.c`, `tests/integration/executor_conformance.c`, `tests/fuzzy/frame.c`, `tests/fuzzy/recovery.c`
Formerly: io-design 46

The I/O layer's tests mirror the core's layers:

- unit tests per module, under `tests/unit`;
- libFuzzer harnesses for the frame decoder (`tests/fuzzy/frame`) and for
  store recovery (`tests/fuzzy/recovery`);
- engine contracts checked over the simulation, through `tests/lib/io_world`;
- the executor conformance suite over both executors
  (decisions/executor-contract-conformance);
- `tests/fuzzy/iocluster`: real engines over one simulated world, with
  fault profiles that extend the flag vocabulary of `tests/README.md`;
- for real I/O, a seeded fault-injecting wrapper executor,
  `tests/lib/faulty_executor`, which forwards records to any executor and
  rewrites results, delays completions and cancels receives, but never
  alters bytes, so it is safe over real files and sockets.

The in-memory host in `tests/lib` and the seeded scheduler in `tests/fuzzy`
remain the core-level layer.

Why: it mirrors the core's layers, and every randomized failure replays from
its seed, the real-I/O ones included through the seeded wrapper.

Rejected: real-I/O-only integration tests. They cannot replay a failure and
cannot inject the faults the simulation and the wrapper do.
