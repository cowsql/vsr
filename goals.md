## split-docs: Make room in the design documents

`tools/docs check` refuses a document over 40,960 bytes, and four that most goals add to are within 2 KB of it: `docs/design/testing.md`, `docs/design/io/overview.md`, `docs/design/core/transition.md` and `docs/design/core/replication.md`. Split them by subject. Text moves and citations follow; nothing else changes.

**Check.** `tools/docs check` passes, and each file that comes out is under 30 KB.

## late-votes: A vote sent before a crash never counts after it
After: split-docs

**Problem.** A write that a client was told is OK can be lost, with never more than one member of three down at a time. A member votes for view 4 and the vote is delayed. It crashes, loses its state and recovers into view 0, helps commit the write, and then its old vote elects a primary that lacks the write. Shown on today's core under `VSR_REPLICATED`, and under `VSR_DURABLE` when the crashed member lost its disk. The test is in the milestone's description.

**Change.** A DO_VIEW_CHANGE says which run of its sender it comes from, and one from an earlier run doesn't count. `incarnation` is random, so two have no order. With five members the new primary may not know of the restart while another voter does. Either votes carry what their sender knows of the others (a crash vector), or the new primary confirms each vote first. Then go through PREPARE_OK, read confirmations, epoch promises and checkpoint coverage: say why an answer from before a crash can't count, or fix it.

**Check.** The test passes in both modes, and so does one with five members. The seeded scheduler delays votes past their sender's recovery, and finds the loss with the fix taken out. A view change still completes when every member has restarted once.

## backup-down: Keep replying while a member is down
After: split-docs

Closes `open/dead-backup-stops-apply`.

**Problem.** A primary applies nothing until every member has been sent the current commitment (`commit_sent`, `src/protocol.c`). With one member dead for more than `batch_entries` operations, it never replies again.

**Change.** Only a RECONFIGURE needs that wait. Limit it to that case, where a lagging member gets a plain COMMIT and the wait ends for a member whose SEND is still outstanding after `retry_ns`.

**Check.** `tests/regression/dead_backup_apply` leaves `XFAIL_TESTS`. The group answers well over `batch_entries` requests with a dead backup, and with the old primary dead after a failover. A RECONFIGURE replaces a dead member, with its SENDs ending RETRY and with them never completing. One case runs over real engines.

## busy-loops: Report a timer only when it would do something
After: split-docs

Closes `open/recovery-deadline-spin`, `open/transfer-deadline-spin` and `open/catchup-election-timeout`.

**Problem.** `vsr_transition_deadline` reports expired timers that nothing acts on, so the host uses a full core while a STORE is outstanding or during a long transfer.

**Change.** Report a timer exactly when the poll would act on it at that time, the view round's `election_at` and the fetch server's `retry_at` included. A catch-up, or a backup's transfer after START_VIEW, that makes progress renews its election timer, so that one slow replica doesn't interrupt a healthy primary.

**Check.** `tests/regression/held_store_deadline` leaves `XFAIL_TESTS`, also with the STORE held past `view_timeout_ns`. The same for each kind of round. Transfers several times longer than `view_timeout_ns` leave the view alone; one whose source dies doesn't. The seeded scheduler checks every reported deadline.

## known-bugs: Fix the recorded bugs that stop a healthy replica
After: split-docs

Eight open records, found by reading, describe a replica that fails or stops making progress with nothing wrong on its disk: `engine-refused-request-holds-admission`, `store-versions-sized-like-op-ring`, `store-base-merge-before-pack`, `client-load-checked-against-safe-commit`, `store-restore-drops-admissions`, `snapshot-drop-base-closes-under-cold-read`, `deferred-capture-stops-advertising` and `witness-stale-remote-anchor`.

**Change.** For each, a test that shows it, then the fix its record proposes. If no schedule can reach one, delete the record and say why in the covering document.

**Check.** One test per record, failing before its fix.

## crash-safe-files: Files that a crash can't leave half made
After: split-docs

Closes `open/store-creation-not-crash-safe`, `open/store-replicated-anchor-before-media` and `open/store-short-superblock-write`.

**Change.**
- Create the log under a temporary name, flush it, rename it and fsync the directory before READY. Today a crash can leave half a log, or lose a whole one with its completed SYNCs.
- In both modes a checkpoint's clients file, its directory entry and the application's image are on media before its PUBLISH is written, and the old ones go only once the PUBLISH is on media. No commit waits for this. `VSR_REPLICATED` syncs none of them today.
- A short superblock write is a write error.
- The simulation loses unsynced creates, renames and unlinks at a crash.

**Check.** Crash after each record submitted and each completion: the log is absent or whole, and its checkpoint can be installed. A durable replica that crashes after its first OK SYNC recovers every synced entry.

## restart: Every crashed node can start again
After: late-votes, crash-safe-files

Closes `open/store-recovery-read-errors-as-damage` and `open/store-stray-clients-files`.

**Problem.** A damaged or missing log, clients file or application image makes every later start fail.

**Change.** Under `VSR_START_RECOVER`, in both modes, damage is treated like a lost disk: set the log aside, say so in the status, start empty and recover from the peers.
- A valid superblock that names another cluster, replica, mode, block or segment size or format, or a log over the configured limits, is not damage. The start is refused with its own error and nothing is moved. Today a changed segment size reads as `CORRUPT`.
- `ENOMEM`, `EAGAIN`, `EMFILE` and `ENFILE` are retried without limit. `EIO` on one range is damage after a stated number of tries.
- Files set aside get a random suffix and are never deleted. Without room for a new log the replica waits, and its status names them.

**Check.** Damage each kind of file, twice in a row, in both modes: the node returns to NORMAL and the damaged logs are kept. Change each option that shapes the log: the start is refused, and the old option still works. A group of one with a damaged log stays up in RECOVERING.

## store-retry: The store waits for a full or failing disk
After: known-bugs, restart

Closes `open/store-slot-fail-transient-holds`, `open/store-growth-failure-fences` and `open/store-continue-written-stops`.

**Problem.** When the disks are too full for the log to grow, all replicas end FAILED, and freeing space changes nothing.

**Change.**
- A failed write or growth is tried again with a delay, the same bytes to the same blocks. After a failed flush the data is written again first, so the ring keeps unflushed bytes.
- A STORE waits only for something that frees without a later STORE. The core stops taking entries while there is still room for one checkpoint, and starts it. New clients get LIMIT when the client table is full.
- A cold read, base load or SNAPSHOT_SYNC that fails for a passing reason doesn't fail the replica.
- Both modes hold back alike: past `write_behind_bytes` unwritten, a member takes no new write until the disk works. `on_write_error` and the memory-only mode go away. This is the owner's choice.

**Check.** The simulation gains disk faults for one node, hangs of any length, and failed flushes that lose data. Then ENOSPC and EIO, in both modes, on one node and on all, also during a checkpoint and with `max_entries` reached: no replica fails, no answered operation is lost, and answers resume with no restart.

## storage-step-down: A node with a stuck disk lets others lead
After: late-votes, backup-down, busy-loops, store-retry

**Problem.** A primary whose disk hangs keeps sending heartbeats, so the group answers nothing with two healthy nodes. A backup with a stuck disk stops taking input, and once healed it removes a healthy primary.

**Change.** A primary that hasn't been able to store for about a view timeout stops acting as primary. A member that can't store neither starts a view change nor raises its view; it drops PREPAREs it can't keep and takes other messages. While fewer than a quorum can store, views don't keep changing, requests get BUSY and causal reads are answered. Hot loads pass a hung cold read. The status says what the replica waits for, and the errno.

**Check.** A hang, ENOSPC and EIO, in both modes: on a backup the group keeps answering; on the primary another takes over; on all nodes the view moves by at most one and writes resume once the fault ends. A backup that heals leaves the view alone.

## engine-shortage: Keep running when the kernel refuses memory, files or network
After: store-retry

Closes `open/engine-submit-failure`, `open/uring-midbatch-flush-errors`, `open/engine-file-slots-undercounted`, `open/engine-failed-slot-clear`, `open/link-dial-no-entry-queue`, `open/link-connect-no-timeout`, `open/link-accept-flood-orphans` and `open/engine-run-drops-elimit`.

**Problem.** One ACCEPT that fails with ENOMEM stops every replica on the engine, and a refused submission loses its records.

**Change.**
- Three written lists of errnos: shortage (retried), environment such as `EADDRINUSE` (retried, shown in the status), programming error (alone stops the engine). Listener setup too.
- `submit_and_wait` reports how many records it took, and the rest is offered again.
- The log's file slot is set aside, and a failed slot clear is done again before reuse.
- A dial has its own timeout, and one that finds no link entry completes its waiting SENDs RETRY. ACCEPT isn't armed while no link entry is free.
- `vsr_io_run` gets a hook for refused events.

**Check.** One test per line. With each errno of the first two lists, on records and on the submission, the engine keeps running and the group answers again once the fault ends. Links come back within the dial timeout plus the longest backoff.

## random-io: Random fault testing of the whole I/O stack
After: storage-step-down, engine-shortage

First half of `open/test-io-cluster-scheduler`. Closes `open/store-status-durable-replicated`.

**Change.** A seeded program, `tests/fuzzy/iocluster`, over real engines in the simulated world: three to five nodes, random sizes, crashes, partitions, disks that fill, fail or hang and recover, damaged files on at most `f` members, kernel shortages and checkpoints, in both modes. Under `VSR_REPLICATED` at most `f` members are down or recovering at once. One seed replays a run. It lands with the faults that pass; a seed that fails becomes an open record and a change of its own.

**Check.** After every action: each command executes once, replicas agree, what the disk had flushed survives a crash, a replica fails only with CORRUPT after drawn damage, and no engine stops. Once faults stop, every node catches up and requests are answered, also with one member down. A few seeds run in `make check`. With the dead-backup wait, the unsynced directory, the missing rewrite or the fatal ACCEPT put back, 1,000 seeds find it.

## random-io-clients: Random testing with real clients
After: random-io

Closes `open/decide-route-compares-older-entry`.

**Change.** Extend `iocluster` with clients built on `vsr-client.h`, which has never run against real engines, over the application of `examples/kv.c`: crashes with and without saved state, linearizable and causal reads.

**Check.** Checked key by key with a stated bound on open requests, every history is linearizable, and each request executes at most once across retries, redirects and client restarts.

## random-io-members: Random testing with membership changes
After: random-io-clients

Closes `open/test-io-cluster-scheduler` and `open/epoch-fence-stranded-by-normal`.

**Change.** `iocluster` draws learners, joins, removals, and the replacement of a dead member, at any point of the other faults.

**Check.** The checks of the two goals above hold, and every member of the final group ends in its epoch.
