# Replication

Covers: `src/protocol.c`, `src/protocol.h`
Contract: `include/vsr.h`; `DESIGN.md` "Replication and recovery"; `docs/protocol.md` "Authority and quorums", "Preparation and view change"; `docs/vsr-api.md` "Requests, replies, and reads", "Indexed storage"
Tests: `tests/integration/replication.c`, `tests/integration/normal_contract.c`, `tests/regression/trim_resend.c`

Status: not yet migrated. There is no internal design doc for normal-case replication yet, and
no old document holds one. Read the code with
[DESIGN.md](../../../DESIGN.md), [docs/protocol.md](../../protocol.md) and
[docs/vsr-api.md](../../vsr-api.md).
