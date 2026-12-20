# The engine arms no TIMEOUT record: every engine deadline is an entry of one deadline set

Governs: `src/io/deadline.c`, `src/io/deadline.h`, `src/io/engine.c`, `include/vsr-io.h`
Formerly: 40

The engine never arms a kernel timer for itself. Every engine deadline
(core deadlines, dial backoff, handshake and idle timeouts, the flush
interval, the sync delay, stream inactivity, the snapshot module's step
retry) is an entry of one deadline set. `vsr_io_prepare` reports the
earliest entry as its deadline, unless a deferred completion is due
sooner (decisions/step-loop), its batch filled, or a stream waits for
nothing but the next poll. The last two make the deadline now. The caller
uses it to bound the loop's wait. `vsr_io_poll` drains the entries that are
due. It dispatches the link, dial and stream entries to their modules. The
core, flush, sync and snapshot entries need no dispatch, since the poll's
TIME event and the store's and snapshot module's polls check them.

How handles are numbered and ties break: decisions/deadline-tie-break.
How entries armed while completions are processed are moved to the next
poll's time: decisions/engine-kernel-for-links.

Why: One mechanism, no kernel timers to cancel or update, and the loop
already blocks with a deadline.

Rejected: A timer record per deadline: kernel timers to cancel and update
beside the deadline the loop already blocks with.
