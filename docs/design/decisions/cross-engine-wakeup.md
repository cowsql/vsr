# Applications own cross-engine wakeups; socket options are two records

Governs: `include/vsr-io.h`, `tests/lib/uring_executor.c`, `src/sim/exec.c`
Formerly: 30

Engines share nothing, one per thread. Only the owner thread calls into an
engine. An application queues work for another engine and wakes its owner
loop through a mechanism of its choice, for example an `eventfd` or a
native `MSG_RING` entry. The borrowed-ring kit does not wake a ring. The
executor interface still has `wake`: Linux tests use an eventfd and the
simulation marks its node ready.

Socket options are two executor operations, `GETSOCKOPT` and `SETSOCKOPT`.
What each serves on both executors is in
decisions/executor-conformance-cases.

Why: the caller owns the wait and chooses how to end it. Getting and setting
an option have different result semantics, so one record would be ambiguous.

Rejected:

- Engine-mediated wake: it delegates to the caller's driver without doing
  engine work.
- A `MSG_RING` record: applications can add native entries between batches
  and the engine itself has no need for one.
- One ambiguous `SOCKOPT` operation for both directions.
