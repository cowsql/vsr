# The core's cost is measured only in part

Kind: gap
Affects: `tests/benchmark/core.c`

`docs/design/model.md` says allocation, copying, cache behavior, throughput and
latency require measurement. `make benchmark` (`tests/benchmark/README.md`)
reports arena bytes, step counts, core nanoseconds per request and p50/p99
step latency for a small configuration matrix, in an uninstrumented build.
What is missing:

- CI does not run it, so no change is measured unless someone runs it by
  hand, and it has no thresholds;
- nothing counts copies or measures cache behavior. The benchmark's README
  points at an external hardware-counter profiler instead.

Public structure sizes are checked by `tests/integration/header.c`, but
they are not performance evidence.

A CI job that runs `make benchmark` in an optimized build and keeps its
CSV, and a copy counter in the in-memory host or a hardware-counter run of
the benchmark, would close it.
