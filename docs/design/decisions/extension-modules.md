# Cold protocol modules sit behind one extension table and own tag ranges

Governs: `src/extension.c`, `src/extension.h`, `src/protocol.c`, `src/protocol.h`

The normal replication path (`src/protocol.c`) holds the hot state. Four
modules hold the rest: transition (view change, recovery, transfer),
checkpoint, epochs and reads. Each module has its own size function and
sub-arena, laid out by `src/extension.c` inside the protocol's arena. The
protocol reaches them through the `vsr_extension_*` hooks: event
dispatch, poll, completion, deadline, stop, boot, apply gates, commit and
NORMAL notices, and the oldest store revision they still need. Its one
direct call is `vsr_epochs_ready`, which gates a CHECK_EPOCH reply.

Completion tags are partitioned. The protocol's own tags lie below 256
(`VSR_TAG_EXTENSION`). Transition, checkpoint and epochs each own the range
of 256 starting at their `VSR_TAG_*_FIRST`, and reads owns every tag from
`VSR_TAG_READ_FIRST` (1024). A completion is routed by the low 32 bits of
its tag alone, so no module reads another's operations; the high 32 bits
carry the owner's own data.

Why: the design keeps "frequently accessed state separate from transfer and
checkpoint state" ([DESIGN.md](../../../DESIGN.md), "Memory, scheduling,
and failure"). `src/extension.h` calls the modules "cold, independently
bounded": each sizes its own arena from the options, allocates nothing and
owns no global data. `src/protocol.h` gives the reason for the tag ranges:
"Completion tags are partitioned so extension modules can own their
effects."

Rejected: keeping every module's state in the protocol's own struct, which
would mix cold transfer and checkpoint state into the hot path's layout that
the design separates.
