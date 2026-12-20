# Test executors are selected at run time through an interface

Governs: `include/vsr-sim.h`, `tests/lib/uring_executor.c`, `tests/lib/io_world.c`
Formerly: 8

The tests choose how to execute records at run time with
`struct vsr_io_executor_ops` in `vsr-sim.h`, not a compile-time switch. The
interface is batch-shaped: one indirect call per submit and one per reap,
with the per-record work inside the executor. The engine is not an executor
client. Its only indirect calls are the lifecycle registrar's two
operations. Production callers use the kit directly to translate their
records and drive their own ring.

Why: an indirect call costs a few nanoseconds when predicted and tens under
retpoline, against a syscall and submission-queue preparation that cost far
more per batch, so the indirection costs well under a percent. If a profile
ever disagrees, selecting a backend statically or devirtualizing with LTO is
a mechanical change that touches no contract.

Rejected: a compile-time backend switch. The indirection it would remove
costs well under a percent, and static selection remains available later as a
mechanical change.
