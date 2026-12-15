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

## crash-safety: Lose nothing promised when the power fails

Closes `open/store-creation-not-crash-safe`,
`open/store-replicated-anchor-before-media` and
`open/store-short-superblock-write`.

**Problem.** What each one costs depends on the durability mode. Under
`VSR_DURABLE` a replica may rely on its disk. Under `VSR_REPLICATED` nothing
waits for a flush, and a restarted replica always recovers from its peers: no
committed data is lost here, but the replica doesn't come back by itself.

1. Both modes: the log is created in place. A crash during creation leaves a
   file that every later start calls CORRUPT, and the replica fails.
2. `VSR_DURABLE`: nothing fsyncs the directory after the log is created. Until
   the first checkpoint's sync, a machine crash can lose the whole log, with
   every SYNC that had completed OK.
3. `VSR_REPLICATED`: the previous checkpoint's clients file is deleted once the
   new checkpoint's PUBLISH is stored, which may be before it is on media. A
   power loss in between recovers the old checkpoint without its file, and the
   replica fails with CORRUPT.
4. Both modes: a superblock write that completes short is taken as complete.

**Change.**
- For 1 and 2, create the log under a temporary name, flush it, rename it and
  fsync the directory before the store reports READY. A leftover temporary file
  is replaced at the next start.
- For 3, keep the old file until the PUBLISH is on media. The core issues no
  SYNC under `VSR_REPLICATED`, so it can't tell; delaying the unlink in the
  snapshot module until the store has flushed past the PUBLISH looks simpler
  than changing the core. Decide and record it.
- For 4, treat a short superblock write as a write error, as for records.

Add no flush that a commit waits for under `VSR_REPLICATED`.

The simulation never loses a directory entry: an FSYNC of a directory changes
nothing (`docs/design/sim.md`). Add a fault that drops unsynced creates,
renames and unlinks at a crash; without it the tests can't see problem 2, nor
prove the fix for 1.

**Does not change.** The log format.

**Check.**
- A crash at each step of creation, then a restart under each start mode: the
  replica starts clean or recovers, never CORRUPT.
- A durable replica that crashes after its first OK SYNC and before any
  checkpoint recovers every synced entry.
- A crash between PUBLISH and its flush recovers one of the two checkpoints,
  with its file.
- A unit case with a short superblock completion.

## busy-loops: Report no deadline that has already passed

Closes `open/recovery-deadline-spin` and `open/transfer-deadline-spin`.

**Problem.** While a replica recovers and its first STORE is outstanding, or
during a state transfer longer than `retry_ns`, `vsr_transition_deadline`
(`src/transition.c`) reports a timer that has already expired and that nothing
acts on. The host wakes at once, finds nothing to do and repeats, using a full
core until the wait ends. A view change, a catch-up and an epoch discovery have
the same shape.

**Change.** Report each timer only while the poll would act on it: the round's
`retry_at` only with its hard state stored and no active target, `election_at`
only for the rounds and targets that use it.

**Does not change.** When any timer fires, or what it does.

**Check.**
- `tests/regression/held_store_deadline` passes and leaves `XFAIL_TESTS`.
- The same test for a view change, a catch-up and an epoch discovery.
- A new test holds a transfer past `retry_ns`, and one a warm-up past
  `view_timeout_ns`.
- The seeded scheduler checks after every consumed TIME that the reported
  deadline is later, or that the core has work to do.

## random-io: Random fault testing of the whole I/O stack
After: backup-down, receive-stall, crash-safety, busy-loops

First half of `open/test-io-cluster-scheduler`.

**Problem.** The core has a seeded scheduler that tries random schedules and
checks safety after every action. The engine, store, links and snapshots have
only scripted scenarios, so a bug that needs an unforeseen order of events goes
unseen. Both stalls above lived in that gap.

**Change.** A seeded program, `tests/fuzzy/iocluster`, over real engines in the
simulated world: three to five nodes, random requests, crashes and restarts,
partitions, disk faults, torn writes, network faults and checkpoints. Draw the
sizes too: command size, pool slabs, log cache and batch, with the pool often
at its minimum. Run both durability modes, each within what it promises: under
`VSR_REPLICATED` at most `f` members are down or recovering at once. One seed
replays a run exactly.

**Check.** After every action:
- each command executes once, and all replicas agree at equal positions;
- everything reported durable before a crash is recovered after it;
- no replica fails itself unless the injected faults justify it.

Once faults stop, every node catches up and requests are answered, also with
one member still down.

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
