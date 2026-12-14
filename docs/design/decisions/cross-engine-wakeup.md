# Cross-engine wakeup is the executor's wake plus an application queue; socket options are two operations

Governs: `include/vsr-io.h`, `src/io/uring.c`, `src/sim/exec.c`
Formerly: io-design 30

Engines share nothing, one per thread. Traffic between engines is an
executor wake (`vsr_io_wake`) plus a queue the application keeps, never a
lock on the hot path. `MSG_RING` is not an executor operation; it may become
one for cross-engine completions.

Socket options are two executor operations, `GETSOCKOPT` and `SETSOCKOPT`.
What each serves on both executors is in
decisions/executor-conformance-cases.

Why: no engine needs `MSG_RING` yet. Getting and setting an option have
different result semantics, so one operation would be ambiguous.

Rejected:

- `MSG_RING` in the first executor: a further operation to specify and
  simulate, with no user.
- One ambiguous `SOCKOPT` operation for both directions.
