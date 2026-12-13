# The engine arms no TIMEOUT record: every engine deadline is an entry of one deadline set

Governs: `src/io/deadline.c`, `src/io/deadline.h`, `src/io/engine.c`, `include/vsr-io.h`
Formerly: io-design 40

The engine never arms a kernel timer for itself. Every engine deadline
(core deadlines, dial backoff, handshake and idle timeouts, the flush
interval, the sync delay, stream inactivity) is an entry of one deadline
set. `vsr_io_prepare` reports the earliest entry as its deadline, which
the loop passes to the executor's wait, and `vsr_io_poll` drains the
entries that are due, dispatching each to its owner.

How handles are numbered and ties break: decisions/deadline-tie-break.
How entries armed while completions are processed are moved to the next
poll's time: decisions/engine-kernel-for-links.

Why: One mechanism, no kernel timers to cancel or update, and the loop
already blocks with a deadline.

Rejected: A timer record per deadline: kernel timers to cancel and update
beside the deadline the loop already blocks with.
