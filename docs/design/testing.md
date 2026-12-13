# Testing

Covers: `tests/lib/check.h`, `tests/lib/faulty_executor.c`, `tests/lib/faulty_executor.h`, `tests/lib/io_world.c`, `tests/lib/io_world.h`, `tests/lib/memory.c`, `tests/lib/memory.h`, `tests/lib/memory_cluster.c`, `tests/lib/memory_cluster.h`, `tests/lib/pure_executor.c`, `tests/lib/pure_executor.h`, `tests/lib/random.c`, `tests/lib/random.h`
Contract: `tests/README.md` (the layers, their conventions and the scheduler profiles)
Tests: `tests/unit/memory.c`, `tests/unit/memory_watch.c`, `tests/unit/random.c`, `tests/unit/faulty_executor.c`

Status: not yet migrated. The test design is still in `docs/io-design.md`
section 9 "Simulation and testing"; in `docs/io-implementation.md` section
9 "Testing plan"; and in `docs/implementation.md` "Work sequence",
"Validation obligations", "Campaigns" and "Coverage of the validation
matrix".
