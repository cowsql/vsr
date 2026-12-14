# The executor is selected at run time through an interface

Governs: `include/vsr-io.h`, `src/io/uring.c`, `src/io/loop.c`
Formerly: io-design 8

The executor seam (decisions/executor-is-the-seam) is an interface at run
time, `struct vsr_io_executor_ops`, not a compile-time switch. The interface
is batch-shaped: one indirect call per submit and one per reap, with every
per-record path direct inside the executor. Two conditions keep it cheap: no
per-operation callback, and no per-operation copy beyond the record itself.

Why: an indirect call costs a few nanoseconds when predicted and tens under
retpoline, against a syscall and submission-queue preparation that cost far
more per batch, so the indirection costs well under a percent. If a profile
ever disagrees, selecting a backend statically or devirtualizing with LTO is
a mechanical change that touches no contract.

Rejected: a compile-time backend switch. The indirection it would remove
costs well under a percent, and static selection remains available later as a
mechanical change.
