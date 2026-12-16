# The end of a recovery wakes no poll

Kind: gap
Affects: `src/io/store.c`

The last record of a recovery is the directory's FSYNC. Its completion only
moves the stage to `RECOVERY_FINISH`. The prepare of that iteration then
runs `recovery_finish`, which makes the store READY and queues the RECOVERY
load's completion. The iteration's poll is over by then, and nothing arms a
deadline, so the core learns of the recovery at the next wake-up from
elsewhere: a record, a message, or its own next deadline. A replica with
nothing else going on starts up to that much later. In the trace of a
restart in `tests/integration/crash_points` (`IOW_TRACE=1`), the next
iteration comes 3 ms after the FSYNC completes.

A creation doesn't have this: it ends in the completion itself
(`creation_done`), before the poll.

To close it: call `recovery_finish` where the FSYNC completes, and drop the
stage.
