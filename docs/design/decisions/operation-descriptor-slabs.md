# Each operation copies its descriptors into its own fixed slab and pins payloads

Governs: `src/owned.c`, `src/core.c`, `src/internal.h`

Every operation slot owns a fixed slab of the arena. Its size is the stride
`plan_arena` computes in `src/core.c` from `sizeof` of the records of
`src/shapes.h`: the operation root, then `batch_entries` entry records and
`batch_entries` client records. Building an operation copies its whole
descriptor graph into those records: the root, its nested epochs,
checkpoints and memberships, the entry and client arrays and the span arrays
(`vsr_operation_copy` in `src/owned.c`). Payload bytes are never copied: the copied spans keep
the adapter's addresses, and the operation holds a reference on every input
lease behind them (`vsr_operation_hold`). The slab is reused, and the holds
dropped, when the operation's completion is admitted, or when an
unissued operation is aborted or recycled by a failure or STOP.

The slab holds the largest graph any operation can carry, so a copy of an
internal graph within the caps cannot fail for lack of space. To keep that
bound finite, a STORE built by the core uses each change type at most once,
and PUBLISH and RESTORE share one checkpoint record; `vsr_operation_copy`
refuses any other shape, and any count above a cap. A copy that fails anyway
is an internal inconsistency:
`vsr_protocol_emit` aborts the operation and fails the instance with
`VSR_FAILURE_INVARIANT`.

Why: the core performs no allocation, and an emitted operation's whole
graph must stay immutable until its completion is accepted, even after the
host overwrites its output array ([include/vsr.h](../../../include/vsr.h),
`struct vsr_op` and `vsr_step_many`). The protocol builds graphs from
working arrays it reuses while operations are outstanding (its batch and
result arrays, its log cache), so the graph cannot point into them. Large
payloads stay in adapter-owned pools: the core "may copy small metadata but
does not flatten payloads" ([model.md](../model.md), "Memory,
scheduling, and failure"), and a lease pin keeps them alive without a copy.

Rejected: copying payload bytes with the descriptors. The design rules it
out, and the arena would grow with command and result sizes.
