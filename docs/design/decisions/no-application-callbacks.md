# The engine exchanges application ops and events without callbacks

Governs: `include/vsr-io.h`, `src/io/loop.c`
Formerly: 3

The application talks to the engine in the core's own vocabulary of ops and
events. `struct vsr_io_op` is a `struct vsr_op` plus its replica and a kind,
and `struct vsr_io_event` is a `struct vsr_event` plus the same. The engine
forwards to the application the core ops it does not execute (APPLY,
READ_READY, every SNAPSHOT_* op, REPLY with the caller's route, RELEASE of
caller leases) and its own rails (`HANDSHAKE`, `STREAM_*`, `STATUS`,
`LINK_WANTED`); the application answers with events. The engine is a filter over the core's
contract, not a second contract.

The application drives the loop; the engine calls no application handlers.
Setup and teardown use the registrar's two buffer registration callbacks.
Init takes the seed as data; the engine does not call out for entropy.

A forwarded rail's descriptor (for example a STATUS copy or a HANDSHAKE
descriptor) lives in its forwarded ring entry. Consume or copy it before the
next call into the engine, except for the status accessors. In particular,
`vsr_io_complete`, `vsr_io_poll` and `vsr_io_submit` can reuse the entry.
Forwarded core ops retain the pin and completion rules of `vsr.h`.

Why: the same op and event shape as the core keeps the application core
pure, which is what makes it testable in the virtual cluster without I/O,
time or allocation (decisions/sans-io-application-mode). It lets the
application, the core and the engine share one outer loop of reap, consume
and queue, submit. And it gives the application a vocabulary it already
knows.

Rejected: a struct of application callbacks, one per operation (apply, read,
capture, install and so on). It would make the application impure, give it a
second contract to learn, and take scheduling away from the caller.
Copying rail descriptors into separate caller buffers would add storage for
each op kind.
