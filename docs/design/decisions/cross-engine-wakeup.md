# Applications own cross-engine wakeups; socket options are two records

Governs: `include/vsr-io.h`, `tests/lib/uring_executor.c`, `src/sim/exec.c`
Formerly: 30

Engines share nothing, one per thread. An application keeps its own queue
and wakes its loop through a mechanism of its choice, for example an
`eventfd` or a native `MSG_RING` entry. The borrowed-ring kit does not
wake a ring. The test executor interface still has `wake`: Linux tests
use an eventfd and the simulation marks its node ready.

Socket options are two executor operations, `GETSOCKOPT` and `SETSOCKOPT`.
What each serves on both executors is in
decisions/executor-conformance-cases.

Why: a wakeup is a property of the host loop. Getting and setting an
option have different result semantics, so one record would be ambiguous.

Rejected:

- A `MSG_RING` record: applications can add native entries between batches
  and the engine itself has no need for one.
- One ambiguous `SOCKOPT` operation for both directions.
