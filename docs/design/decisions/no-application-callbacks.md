# The application boundary has no vtables and no callbacks

Governs: `include/vsr-io.h`, `src/io/loop.c`
Formerly: io-design 3

The application talks to the engine in the core's own vocabulary of ops and
events. `struct vsr_io_op` is a `struct vsr_op` plus its replica and a kind,
and `struct vsr_io_event` is a `struct vsr_event` plus the same. The engine
forwards to the application the core ops it does not execute (APPLY,
READ_READY, every SNAPSHOT_* op, REPLY with the caller's route, RELEASE of
caller leases) and its own rails (`HANDSHAKE`, `STREAM_*`, `STATUS`,
`LINK_WANTED`); the application answers with events. The engine is a filter over the core's
contract, not a second contract.

The only callbacks in `vsr-io.h` are the three optional hooks of
`vsr_io_run` (`struct vsr_io_hooks`: complete, step, prepare), which exist
only for the convenience of the ready-made loop.

Why: the same op and event shape as the core keeps the application core
pure, which is what makes it testable in the virtual cluster without I/O,
time or allocation (decisions/sans-io-application-mode). It lets the
application, the core and the engine share one outer loop of reap, consume
and queue, submit. And it gives the application a vocabulary it already
knows.

Rejected: a struct of application callbacks, one per operation (apply, read,
capture, install and so on). It would make the application impure, give it a
second contract to learn, and stop it sharing the engine's loop.
