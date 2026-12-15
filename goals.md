## backup-down: Keep replying while a member is down

Closes `open/dead-backup-stops-apply`.

**Problem.** A NORMAL primary applies nothing until every other member has
been sent the current commitment (`commit_sent` in `vsr_protocol_poll`,
`src/protocol.c`). A dead member's SENDs complete RETRY, so once it is more
than `batch_entries` behind, the primary commits but never applies or replies
again. It happens with a dead backup, and after a failover, where the old
primary is the dead member.

**Change.** The wait exists for one case: a RECONFIGURE changes the membership
at once, so the old group's last commit must be issued first. Limit the wait to
that case. There too, a member that is far behind or dead must not block:
replacing a dead member is the main reason to reconfigure. One way is to issue
a plain COMMIT to a lagging member instead of waiting for its PREPAREs to catch
up.

**Does not change.** Quorums, wire format, and the order in which a boundary
and the old group's last commit are issued.

**Check.**
- `tests/regression/dead_backup_apply` passes and leaves `XFAIL_TESTS`.
- New case: the primary dies, and the new primary answers well over
  `batch_entries` requests while the old one stays down.
- New case: a RECONFIGURE that replaces the dead member completes.
- One `tests/integration/engine` case over real engines, with more than
  `batch_entries` requests while a node is down.
- The campaigns of `docs/design/testing.md` pass. If the seeded scheduler can
  complete SENDs to a dead member with RETRY, make it do so: completing them
  OK is what hid this bug.

## receive-stall: Never starve the receive pool on cached log entries

**Problem.** The core's log cache keeps the lease of each PREPARE it took, and
each lease pins the pool slab the message arrived in. When cached entries hold
every slab of the ring's share, receives end `-ENOBUFS`. The cache evicts only
for a new or refused input, and none can arrive, so the replica is deaf for
good. With the pool at its documented minimum this stops a three-node group:
40 KB commands, 64 KiB slabs and `log_cache_entries` 32 stall at request 17;
4 KB commands with `log_cache_entries` 128 stall at request 155.

**Change.** When the ring is empty and starved, the engine has the core evict
cached entries that are already stored, until the ring can be filled again. The
core has the function (`vsr_protocol_relieve_pressure`), but calls it only for
a refused input. A ten-line prototype in `poll_replica` (`src/io/loop.c`)
removed every stall above with no added memory. Decide how the engine should
ask: the prototype called a private core function.

**Does not change.** The pool's minimum size. Goal 3 of
`docs/design/draft/fixed-shapes-counted-units.md`, one slab per possible lease,
is not built: for the target workloads it adds 17 MiB (KV store) or 48 to
192 MiB (SQLite). Record that in a decision.

**Check.**
- A regression test over `tests/lib/io_world` stalls before the change and
  passes after it, with the two configurations above. `io_world` needs a
  configurable command size.
- It also passes with two replicas on one engine, where the slabs one replica's
  cache holds starve the other.
- It passes over real rings as well as the simulation.
- `include/vsr-io.h` no longer says slabs above the minimum only buy receive
  throughput.

## restart: Every crashed node can start again

Closes `open/store-creation-not-crash-safe`,
`open/store-replicated-anchor-before-media`,
`open/store-short-superblock-write` and
`open/store-recovery-read-errors-as-damage`.

**Rule.** A node that crashed starts again by itself, in both durability modes,
whatever the crash left on its disk. The modes differ only in what is promised
about data and in how many failures the group survives.

**Problem.**
1. Both modes: a log that is damaged, or was only half created, makes every
   later start fail. The replica ends FAILED until a person clears its files.
2. `VSR_DURABLE`: nothing fsyncs the directory after the log is created. Until
   the first checkpoint's sync, a machine crash can lose the whole log, with
   every SYNC that had completed OK.
3. `VSR_REPLICATED`: the previous checkpoint's clients file is deleted once the
   new checkpoint's PUBLISH is stored, which may be before it is on media. A
   power loss in between leaves a checkpoint without its file.
4. Both modes: a superblock write that completes short is taken as complete.

**Change.**
- Under `VSR_START_RECOVER`, a store that can't be read back is treated like a
  lost disk: set the damaged files aside, report it in the status, start empty
  and recover from the peers. The protocol already allows this for a missing
  store, also under `VSR_DURABLE`. The files are kept, never deleted: in a group
  of one they may be the only copy.
- A read that fails for a passing reason is retried. It is not damage.
- Create the log under a temporary name, flush it, rename it and fsync the
  directory before the store reports READY.
- Keep the old checkpoint's file until the PUBLISH is on media. The core issues
  no SYNC under `VSR_REPLICATED`, so the snapshot module is the likely place.
- Treat a short superblock write as a write error, as for records.
- The simulation never loses a directory entry. Add a fault that drops unsynced
  creates, renames and unlinks at a crash.

This reverses "corruption fences the replica" in `docs/design/model.md` and
amends `decisions/recover-missing-log`.

**Does not change.** The log format. Files that belong to another cluster,
replica or durability mode still refuse to start: that is a wrong path, not a
crash. Under `VSR_REPLICATED` no commit waits for a flush.

**Check.**
- Crash at each step of creation, of a checkpoint and of normal writing, then
  restart: the node always returns to NORMAL with the others.
- Damage each kind of file on one node, in both modes: the node returns to
  NORMAL and the damaged files are still there.
- A durable replica that crashes after its first OK SYNC and before any
  checkpoint recovers every synced entry.
- A group of one with a damaged log stays up in RECOVERING, files kept.

## busy-loops: Report no deadline that has already passed

Closes `open/recovery-deadline-spin`, `open/transfer-deadline-spin` and
`open/catchup-election-timeout`.

**Problem.** While a replica recovers and its first STORE is outstanding, or
during a state transfer longer than `retry_ns`, `vsr_transition_deadline`
(`src/transition.c`) reports a timer that has already expired and that nothing
acts on. The host wakes at once, finds nothing to do and repeats, using a full
core until the wait ends. A view change, a catch-up and an epoch discovery have
the same shape.

**Change.** Report each timer only while the poll would act on it: the round's
`retry_at` only with its hard state stored and no active target, `election_at`
only for the rounds and targets that use it.

In the same timers: a catch-up that keeps making progress renews its election
timer. Today one slow replica that needs longer than `view_timeout_ns` to catch
up starts a view change and interrupts a healthy primary.

**Does not change.** When any other timer fires, or what it does.

**Check.**
- `tests/regression/held_store_deadline` passes and leaves `XFAIL_TESTS`.
- The same test for a view change, a catch-up and an epoch discovery.
- A new test holds a transfer past `retry_ns`, and one a warm-up past
  `view_timeout_ns`.
- A catch-up several times longer than `view_timeout_ns` leaves the view alone;
  one whose source dies still starts a view change.
- The seeded scheduler checks after every consumed TIME that the reported
  deadline is later, or that the core has work to do.

## storage-trouble: Keep running when the disk is full, failing or stuck
After: backup-down, restart

Closes `open/store-slot-fail-transient-holds`,
`open/store-growth-failure-fences`, `open/store-restore-drops-admissions`,
`open/store-continue-written-stops` and
`open/client-load-checked-against-safe-commit`.

**Rule.** Running out of something is normal. The replica stays up, does what
it still can, and carries on by itself once the shortage ends, with no restart.

**Problem.** Measured in the simulation with three nodes:
- Disks too full for the log to grow: all three replicas end FAILED. Freeing the
  space changes nothing. Restarting all three brings a durable group back, but
  a replicated one stays RECOVERING. `VSR_IO_WRITE_ERROR_CONTINUE` doesn't help.
- The primary's disk hangs: it keeps sending heartbeats, so nobody takes over
  and the group answers nothing, with two healthy nodes.
- `max_entries` operations pass without a checkpoint: replicas end FAILED with
  nothing wrong on disk. A full disk leads here too, as it stops checkpoints.

**Change.**
- A failed or impossible write never fails the replica. The STORE or SYNC is
  held and the write retried with a delay until it succeeds. After a failed
  write or flush, the data is written again from memory before the next flush:
  a flush that succeeds after one that failed proves nothing about the earlier
  data.
- The same for the store's own limits: log slots, the operation index and the
  client table. The STORE waits, or the new client is told LIMIT.
- Meanwhile the replica keeps its links, answers what it can from memory, and
  votes only for what it can keep in its mode.
- A primary that hasn't been able to store for about a view timeout stops acting
  as primary, so that a healthy member takes over. A member that can't store
  doesn't try to become primary. When no member can store, the group waits
  without changing views over and over.
- The status says that the replica is waiting, for what, and the errno.
- `on_write_error` goes away: there is one behaviour. Amend
  `decisions/no-split-writes`.
- The client lookup that mistakes a restore for corruption, and the restore that
  forgets clients being admitted, are fixed as their records say.

**Does not change.** `VSR_DURABLE` never acknowledges what isn't flushed. A
record found damaged while running still stops that replica; the goal `restart`
brings it back.

**Check.** For each of ENOSPC, EIO and a hang, in both modes:
- on one backup, the group keeps answering;
- on the primary, another takes over and the group keeps answering;
- on all nodes, nothing fails, and answers resume once the fault ends, with no
  restart and no operation lost;
- the same for `max_entries` and a full log held by a checkpoint copy.

## engine-shortage: Keep running when the kernel refuses memory, files or network
After: receive-stall

Closes `open/engine-submit-failure`, `open/uring-midbatch-flush-errors`,
`open/engine-file-slots-undercounted`, `open/engine-failed-slot-clear`,
`open/link-dial-no-entry-queue`, `open/link-connect-no-timeout` and
`open/link-accept-flood-orphans`.

**Rule.** As in `storage-trouble`. vsr allocates nothing once it runs, so a
memory shortage reaches it only as a kernel call that fails.

**Problem.** Found by reading the code:
- A listener's ACCEPT that fails with anything but a descriptor shortage or an
  aborted connection (so ENOMEM, ENOBUFS or a network error too) sets
  `vsr_io_stats.failure`, and `vsr_io_run` returns. It stops every replica on
  the engine.
- A submission the kernel refuses loses the records of the batch, or makes the
  executor's error permanent.
- Out of file slots, a replica can't open its log and fails.
- After an outage, a dial into a network that drops packets can hang for about
  two minutes before it is tried again.

**Change.** Sort every errno the engine can get into two lists, shortage or
programming error, and write the lists down. A shortage is retried with a delay,
losing nothing; only a programming error stops the engine. Give a dial its own
timeout. Set each replica's log slot aside so that other files can't take it.

**Does not change.** A shortage at start-up, before anything runs, is still
returned to the caller.

**Check.**
- The executor wrapper fails each kind of record, and submission itself, with
  each shortage errno for a while: the engine keeps running, and the group
  answers again once the fault ends.
- Links come back within a set time after every link was cut.

## random-io: Random fault testing of the whole I/O stack
After: backup-down, receive-stall, restart, busy-loops, storage-trouble, engine-shortage

First half of `open/test-io-cluster-scheduler`.

**Problem.** The core has a seeded scheduler that tries random schedules and
checks safety after every action. The engine, store, links and snapshots have
only scripted scenarios, so a bug that needs an unforeseen order of events goes
unseen. Both stalls above lived in that gap.

**Change.** A seeded program, `tests/fuzzy/iocluster`, over real engines in the
simulated world: three to five nodes, random requests, crashes and restarts,
partitions, torn and damaged files, disks that fill up, fail or hang and then
recover, kernel shortages, network faults and checkpoints. Draw the
sizes too: command size, pool slabs, log cache and batch, with the pool often
at its minimum. Run both durability modes, each within what it promises: under
`VSR_REPLICATED` at most `f` members are down or recovering at once. One seed
replays a run exactly.

**Check.** After every action:
- each command executes once, and all replicas agree at equal positions;
- everything reported durable before a crash is recovered after it;
- no replica fails itself, and no engine stops, because of a shortage.

Once faults stop, every crashed node starts again and catches up, and requests
are answered, also with one member still down.

It runs in `make check` with a few seeds, and in a longer campaign by hand.
Putting back either stall makes it fail. Each bug it finds is fixed here if
small, else it gets an open record and a failing test.

## random-io-clients: Random testing with real clients and membership changes
After: random-io

Second half of `open/test-io-cluster-scheduler`; closes it.

**Problem.** The client library (`vsr-client.h`) has never run against real
engines, and nothing random changes the membership over the I/O stack.

**Change.** Extend `iocluster` with client nodes built on `vsr-client.h` over
the key-value application of `examples/kv.c`, clients that crash with and
without their saved state, linearizable and causal reads, learners and
membership changes, including replacing a dead member.

**Check.** What the clients saw is checked against a simple model of the
key-value store: every history must be linearizable, and each client request
executes at most once across retries, redirects and client restarts. It runs in
`make check` with a few seeds.
