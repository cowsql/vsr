# The application wakes its own loops; socket options are two operations

Governs: `include/vsr-io.h`, `src/io/uring.c`, `src/sim/exec.c`
Formerly: 30

Engines share nothing, one per thread. The application queues work for
another engine and wakes its owner loop directly, using the driver's wake
if supplied or an application mechanism on its own ring. Only the owner
thread calls into the engine. `MSG_RING` is not an executor operation.

Socket options are two executor operations, `GETSOCKOPT` and `SETSOCKOPT`.
What each serves on both executors is in
decisions/executor-conformance-cases.

Why: The caller owns the wait and chooses how to end it. Getting and
setting an option have different result semantics, so one operation would
be ambiguous.

Rejected:

- Engine-mediated wake: it delegates to the caller's driver without doing
  engine work.
- `MSG_RING` in the executor: an operation to specify and simulate without
  an engine user.
- One ambiguous `SOCKOPT` operation for both directions.
