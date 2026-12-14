# Engine

Covers: `src/io/engine.c`, `src/io/engine.h`, `src/io/loop.c`, `src/io/replica.c`, `src/io/pool.c`, `src/io/pool.h`, `src/io/slots.c`, `src/io/slots.h`, `src/io/deadline.c`, `src/io/deadline.h`
Contract: `include/vsr-io.h`; `README.md` "Integration"
Tests: `tests/unit/engine.c`, `tests/unit/engine_tables.c`, `tests/unit/pool.c`, `tests/unit/slots.c`, `tests/unit/deadline.c`, `tests/integration/engine.c`

Status: not yet migrated. The engine's design is still in
`docs/io-design.md` section 7 "Application boundary", all but "Joint
snapshot ops", and in `docs/io-implementation.md` section 3 "Modules",
"Pool", "Slots", "Deadlines" and "Engine", and section 7 "Engine
internals".
