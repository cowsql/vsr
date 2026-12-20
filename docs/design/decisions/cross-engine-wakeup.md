# Applications own cross-engine wakeups; socket options are two records

Governs: `include/vsr-io.h`, `include/vsr-sim.h`, `tests/lib/uring_executor.c`, `src/sim/exec.c`
Formerly: 30

Engines share nothing, one per thread. Only the owner thread calls into an
engine. An application queues work for another engine and wakes its owner
loop through a mechanism of its choice, for example an `eventfd` or a
native `MSG_RING` entry. Neither the engine nor the borrowed-ring kit
provides a wake function. A `DEFER_TASKRUN` ring does not reliably wake
epoll or another ring polling its fd; omit that flag if the loop waits
elsewhere. The executor interface in `vsr-sim.h` has `wake` for tests:
the Linux driver uses an eventfd, and the simulation marks its node ready.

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
