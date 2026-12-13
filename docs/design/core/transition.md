# View change, recovery and state transfer

Covers: `src/transition.c`, `src/transition.h`
Contract: `include/vsr.h`; `DESIGN.md` "Replication and recovery"; `docs/protocol.md` "Preparation and view change", "Restart and persistence"; `docs/vsr-api.md` "Log and checkpoint transfer"
Tests: `tests/integration/transitions.c`, `tests/integration/view_change_edges.c`, `tests/regression/recovery_coverage.c`

Status: not yet migrated. There is no internal design doc for view change, recovery and state transfer yet, and
no old document holds one. Read the code with
[DESIGN.md](../../../DESIGN.md), [docs/protocol.md](../../protocol.md) and
[docs/vsr-api.md](../../vsr-api.md).
