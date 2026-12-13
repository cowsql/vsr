# Core

Covers: `include/vsr.h`, `src/core.c`, `src/internal.h`, `src/owned.c`, `src/objects.c`, `src/objects.h`, `src/checked.c`, `src/checked.h`, `src/extension.c`, `src/extension.h`
Contract: `include/vsr.h`; `DESIGN.md`; `docs/vsr-api.md` "Initialization", "Driving the core", "Ownership and resource accounting", "Application operations and failures"
Tests: `tests/integration/api_contract.c`, `tests/unit/layout.c`, `tests/unit/runtime.c`, `tests/unit/descriptors.c`, `tests/unit/objects.c`, `tests/unit/checked.c`

Status: not yet migrated. There is no internal design doc for the core's arena, step loop, descriptors and checked arithmetic yet, and
no old document holds one. Read the code with
[DESIGN.md](../../../DESIGN.md), [docs/protocol.md](../../protocol.md) and
[docs/vsr-api.md](../../vsr-api.md).
