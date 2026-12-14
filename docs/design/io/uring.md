# io_uring executor

Covers: `src/io/uring.c`, `src/io/uring.h`, `src/io/uapi/io_uring.h`, `src/io/uapi/io_uring/zcrx.h`, `src/io/uapi/README.md`
Contract: `include/vsr-io.h`; `docs/development.md` (the kernel it needs)
Tests: `tests/unit/uring_translate.c`, `tests/integration/uring_smoke.c`, `tests/integration/uring_refusals.c`, `tests/integration/executor_conformance.c`

Status: not yet migrated. The executor's design is still in
`docs/io-design.md` section 2 "Platform baseline", and in
`docs/io-implementation.md` section 3 "Modules", "Executor: io_uring", and
section 8 "Executor contract".
