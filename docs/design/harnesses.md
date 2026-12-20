# Oracles and harnesses

Covers: `tests/lib/check.h`, `tests/lib/faulty_executor.c`, `tests/lib/faulty_executor.h`, `tests/lib/history.h`, `tests/lib/io_world.c`, `tests/lib/io_world.h`, `tests/lib/kv_application.c`, `tests/lib/kv_application.h`, `tests/lib/linearize.c`, `tests/lib/linearize.h`, `tests/lib/memory.c`, `tests/lib/memory.h`, `tests/lib/memory_cluster.c`, `tests/lib/memory_cluster.h`, `tests/lib/pure_executor.c`, `tests/lib/pure_executor.h`, `tests/lib/random.c`, `tests/lib/random.h`
Contract: `tests/README.md` (the layers, their conventions and the scheduler profiles)
Tests: `tests/unit/memory.c`, `tests/unit/memory_watch.c`, `tests/unit/memory_cluster.c`, `tests/unit/random.c`, `tests/unit/faulty_executor.c`, `tests/integration/executor_conformance.c`, `tests/unit/engine.c`, `tests/unit/linearize.c`, `tests/integration/kv_world.c`, `tests/integration/restart.c`, `tests/integration/restart_join.c`, `tests/regression/restart_join_base.c`

## Purpose

This doc holds the oracles that vsr's tests check, the shared harnesses in
`tests/lib/` that run them, how the I/O world reports a misuse, the
harnesses' own tests, and their known limits.

[testing.md](testing.md) holds the invariants of testing, the test layers,
what each layer proves, the validation matrix and the edges.

## How it works

### Oracles

Oracles are numbered by harness so tests and comments can cite them, for
example "oracle H4".

**Histories across a restart.** The last normal view's restart number
(`vsr_status.restart`) labels the public history, not the current view.
During a foreign join the live public report and progress stay in the old
history while RESTORE and INSTALL begin work in the new one. The harnesses
label working observations from the store's foreign RESTORE, not from a
later-view hint alone: in-memory records carry the staged number per store
revision, and the I/O world observes the packed RESTORE sequence and uses it
once it is in the applicable frontier. Application operations keep their
working label if their completion is delayed.

The first installed report for a number fixes its survived position S and
stored `origin`. A staged base is not a report. A crash that recovers an
intermediate revision may find the old report cleared on disk; that revision
does not supply a new lineage report for the old number. Every installed
report for a number must agree on S and `origin`. The new history inherits
observations through S from numbers `origin` through its own; beyond that
prefix the histories are independent. Shared prefixes compose, and a report
or a prefix observation can arrive in either order. The harnesses retain
earlier observations across crashes and do not infer missing entries or
results from a report alone.

**In-memory host** (`tests/lib/memory_cluster.c`, over `tests/lib/memory.c`).
H1 to H9 and H11 run inside every call that steps a core or executes or
completes an effect; H10 runs after every round of `mem_cluster_run`, after every
scheduler action, and wherever a test calls `mem_cluster_check`. A failure
aborts. Most print the node, the operation and the values seen; H1, H10,
most of H6 and H9's apply order are plain `CHECK`s, which print only file,
line and condition.

- **H1 Pins.** Every graph the core still borrows is unchanged before and
  after every step: each outstanding effect's operation graph and each
  accepted event's input graph, compared byte for byte with a copy taken
  when it was pinned. Only the effect whose completion the step consumed
  is exempt.
- **H2 Leases and STOPPED.** A RELEASE names a lease the host accepted and
  still holds. A core reporting STOPPED has no outstanding operation, no
  unreleased lease, and has accepted one completion per operation it
  emitted.
- **H3 Mutation fences.** APPLY, SNAPSHOT_CAPTURE and SNAPSHOT_INSTALL are
  never outstanding together, and none overlaps a READ_READY, at issue or
  at execution.
- **H4 Read fences.** A READ_READY names an admitted cookie, once; its
  `applied` is at least the barrier's `min_op`, for a linearizable read at
  least the commitment at admission, and equals the application's applied
  position.
- **H5 Storage shape.** Each STORE is a well-formed transaction on the
  revision before it: appends contiguous, truncation above the commitment,
  hard state never going back in epoch, nor within an epoch in view, except
  in a RECOVERING record that stays at or above the last normal view
  (decisions/recovery-takes-the-told-view), nor within an epoch in phase,
  nor in role once STEADY (decisions/hard-state-continues-the-last). A
  checkpoint is at or below the commitment and a CLIENTS update never
  changes a completed result. A RESTORE with just HARD_STATE replaces
  the checkpoint and client table, possibly with an empty base, and
  keeps entries only if there is no gap after the base. Working commitment
  goes back only in a RESTORE whose hard state's view carries a later restart
  number than its last normal view. Stored observations after that RESTORE
  belong to the staged history until the installed record names it. An
  observed stored revision never goes back in its last normal view's number. A full member publishes, restores or sends a
  named CHECKPOINT only for a snapshot it holds durably, under both
  policies, and recovers only such a one. A
  snapshot whose SNAPSHOT_SYNC ended RETRY is never synced again and counts
  as not durable until its DROP and another FETCH.
- **H6 Prerequisites.** Each operation's dependencies are in the store at
  issue (the durable frontier under the durable policy, else the readable
  one): APPLY's entries committed and equal to the stored ones; a SEND's
  epoch and view not ahead of the stored hard state, NORMAL for START_VIEW,
  RECOVERY_RESPONSE and READ_ACK, the log covering what PREPARE,
  PREPARE_OK, START_VIEW, RECOVERY_RESPONSE, READ_ACK and EPOCH_STARTED
  vouch for, PREPARE's entries equal to the stored ones; COMMIT,
  START_EPOCH, NEW_EPOCH and CHECKPOINT at or below the stored commitment;
  an executed OK REPLY matching the stored client record.
- **H7 Retention.** A LOAD names a readable revision not yet reclaimed. A
  RECLAIM stays at or below the readable frontier and every revision an
  outstanding LOAD or CAPTURE names. A DROP names a snapshot this
  incarnation holds and a revision at or below the frontier H6 uses; from
  that one on, no revision with a full role names the snapshot as its
  checkpoint (decisions/checkpoint-media-order).
- **H8 Offers.** A DO_VIEW_CHANGE, START_VIEW, RECOVERY_RESPONSE, NEW_STATE,
  LOG or STATE_UNAVAILABLE describes exactly one retained revision of the
  sender's own store and incarnation: its range, commitment, views, epoch,
  checkpoint and every entry it carries. State chunks are contiguous.
- **H9 Execution.** Each node applies entries in op order from its working
  base, using the number of the storage revision the effect works from.
  A request (client, number) executes at one op with one result within a
  history and at a shared-prefix position across histories. An EXECUTED
  reply reports that op and result in its view's number, which must agree
  with the public and ready store histories. A STALE_REQUEST answers only
  a number below the client's latest issued one.
- **H10 Histories.** Applied and committed entries agree at every position
  observed in common within a history and in the shared prefixes across
  histories. A crash does not erase any observation. Each live core's
  stored and durable sequences stay within the host's, and outstanding
  operations and leases equal the host's counts. Working applied cannot
  outrun the application except during an INSTALL that ran but has not
  completed to the core. During a live foreign rebuild, the saved public
  tuple must stay unchanged until a revision names the installed later
  history. Its public applied position is compared with the application's
  only outside that interval; it need not describe staged work.
- **H11 Deadlines.** Once an incarnation has consumed a TIME, a step that
  returns without `MORE` and without an event error reports a deadline
  later than the last TIME, or none. After such a step, a step whose only
  input is a TIME before that deadline emits no operation.

**Seeded scheduler** (`tests/fuzzy/scenario.c`), after every action:

- **S1 No failure.** No live member latches a failure.
- **S2 One primary.** Two NORMAL members in the same epoch and view name
  the same primary.
- **S3 Commitment never goes back within a history.** A member's committed
  position never decreases within an incarnation unless its restart number
  advances. After recovery in the crash floor's number it must still reach
  that floor: the durable hard state's commitment, or under the replicated
  policy, and after a crash that lost the disk, the highest position `f + 1`
  other members of that number reported committed. Recovery must not finish
  in an earlier number than the floor's.
- **S4 Read fences.** A fence comes from the node that admitted its read
  and satisfies `min_op`; a linearizable one covers the commitment at
  admission and comes from the primary of its epoch and view.
- **S5 Replies.** No command reply answers a number its client has not
  issued. A successful CHECK_EPOCH certifies that no live current member is
  NORMAL and STEADY in an earlier epoch.
- **S6 Convergence.** Once faults cease (partitions healed, restartable
  members restarted, held votes released), a new request commits within
  1000 rounds and every member reaches the state `tests/README.md` "Failure
  budget" requires.
- **S7 Quiescence.** Every fair run of the host settles within 100,000
  actions.

**I/O world** (`tests/lib/io_world.c`), as each operation arrives:

- **W1 Apply order.** Each replica's APPLY batch continues at its applied
  op plus one. INSTALL can replace the working base while status still
  reports the old history. A held APPLY keeps its number at issue. Carrying
  an applied position into another number without installing a base requires
  that position to be in the shared prefix.
- **W2 One history.** Every COMMAND folds into the application's 64-bit
  digest. APPLY and INSTALL record the digest under the working number;
  they agree after each observed op below 8192 within a history and across
  its shared prefixes. A staged number can have digest observations before
  its first installed report establishes the shared prefix. CAPTURE finds the
  application at the checkpoint's op, and READ_READY at its fence's `applied`.
- **W3 Exactly once.** An EXECUTED reply for one request carries the same op,
  result code and result bytes, compared by a 64-bit hash of the code and
  bytes, within a history and at a shared-prefix position across histories.
  The reply's view supplies its number, not any staged RESTORE. With the
  digest application, a result is the digest at the reply's op in that
  history if known, or empty for a control entry.
- **W4 Stream bytes.** A DATA op that breaks its stream's offset or the
  seeded pattern marks the requester's stream (`mismatch`), which the test
  checks; WRITTEN ops arrive in write order; an application's FETCH
  completes OK only with its whole image, else RETRY.
- **W5 Purity.** No executor call is made inside an armed engine call
  (`tests/lib/pure_executor`, decisions/pure-engine-primitives); the
  first one aborts with its name.
- **W6 Idle replicas.** Where a test asks (`iow_check_idle_replica`), a
  replica has no outstanding operation or lease.
- **W7 Images.** Each replica's application holds an image per snapshot id
  from its CAPTURE or FETCH to its DROP, or to the next CAPTURE when no
  SNAPSHOT_SYNC came for a captured one. A crash loses the images that no
  forwarded SNAPSHOT_SYNC completed `OK` for, and no others. An INSTALL, and
  the checkpoint a full member's recovery names, find their image held,
  unless the test made it lost or damaged (`iow_image_fault`). This holds
  for the images of `iow.application` as for the digest's.
- **W8 Answers.** Where a test asks (`iow_check_answers`), every attached
  member has applied all requests answered as executed in its history and
  at shared positions in other histories. Each is present at the op its
  reply named, no client request is present twice or before an earlier one,
  and the member has its history's digest. `iow_history_at` looks up a digest
  by cluster, number and op, including inherited positions.

**Executors** (`tests/integration/executor_conformance.c`,
`tests/unit/faulty_executor.c`):

- **E1 Conformance.** Each scenario's expectations hold over every
  executor factory, byte for byte the same test body.
- **E2 Transparency.** At rate zero the fault wrapper injects nothing and
  every scenario passes through it unchanged.
- **E3 Faults.** At nonzero rates each fault kind is injected, every byte
  still arrives once and in order, and a zero-copy result precedes its
  NOTIF.

**libFuzzer targets** (`tests/fuzzy/`); every input runs under ASan and
UBSan, and nothing may crash:

- **F1** `checked`: overflow-checked addition and multiplication are
  symmetric and exact, and fail only on overflow, leaving the output alone.
- **F2** `validation`: the validator refuses graphs whose counts exceed
  their limits before traversing them.
- **F3** `frame`: every decoder, over input split into one to four cursor
  pieces, either refuses the bytes or yields a graph that re-encodes to
  them (where the encoding is canonical) within the sizing functions'
  bounds.
- **F4** `entry`: an APPEND payload's skipped entries are measured by an
  independent walk; an accepted entry stays within the limits and its
  region budget and re-encodes to its own bytes.
- **F5** `recovery`: recovery of a store image built and damaged by the
  input agrees with an independent reading of the raw bytes, and the
  model's log and client records read back.
- **F6** `cluster_fuzz`: H1 to H11 and S1 to S7 under schedules the fuzzer
  chooses.

**Walkthroughs:** **X1.** Each walkthrough `CHECK`s the protocol state it
narrates.

**Seeded I/O scheduler** (`tests/fuzzy/iocluster`): its I1 to I10 are in
[iocluster.md](iocluster.md) "Oracles", and I11 in
[iocluster-members.md](iocluster-members.md) "Oracles".

### The harnesses

**`check.h`** defines `CHECK(condition)`: active under `NDEBUG`, it prints
the file, line and condition to standard error and aborts.

**`random`** is PCG XSH-RR 64/32 with explicit modular arithmetic, so a
(seed, stream) pair gives the same output on every C11 target.
`test_random_bounded` draws without bias by rejection. It serves the
scheduler, the fault wrapper and the unit tests' random walks; no
randomness enters the core.

**`kv_application`** is a small deterministic key-value store with the
callbacks of `struct mem_application`: text commands (`set`, `get`, `del` and
`incr`), short text results, and the map as text for its image. The
walkthroughs plug it into `memory_cluster`; `tests/integration/kv_world` and
the client programs of `tests/fuzzy/iocluster` plug it into `io_world`.

**`linearize`** checks a key-value history for linearizability, each key
apart, against a sequential model of one key's value that the caller passes.
`lin_check` answers 0 (linearizable), 1 (not) or -1 (refused, below), and
names the key and an operation it could not place; `lin_print` prints a
key's operations.

- *Order.* An operation precedes another when it returned strictly before the
  other was invoked; equal times are concurrent. One with no response
  (`LIN_NEVER`) takes effect once after its invocation, or never. One that
  completed with an unknown result is ordered like any other, and its result
  isn't compared.
- *Search.* It is Wing and Gong's, with Lowe's memoization of the operations
  taken and the value. The earliest return among the completed operations not
  yet taken is a state's limit: every completed operation that returned before
  it is taken, and none invoked after it is. So the operations open at the
  limit are the only ones in doubt and the only ones that can come next, and a
  state is the limit, a bit for each operation open then, and the value.
  States and values are numbered in hash tables, and each state is expanded
  once. The history is linearizable when a state has no limit left; otherwise
  the failure names the operation at the furthest limit reached.
- *Bound.* A key with more than `LIN_WINDOW`, 16, operations open at one
  instant, both ends included, is refused with -1, before any key is searched.
  There is no bound on a key's operations or distinct values; time and memory
  grow at worst exponentially with the operations open at once. An operation
  with no response stays open to the end.
- *No shortcut for an operation that changes nothing.* Taking it at once would
  lose orders: a second `set` of the same value may be needed after a `del`.

**`memory`** has two parts.

- A graph (`struct mem_graph`) owns allocations that die together. Its
  clone functions copy a descriptor's whole reachable tree, scatter and
  gather bytes included, so the host never keeps a pointer into memory the
  core may reuse. A graph can watch the sources it was cloned from, or
  freeze its own allocations; `mem_graph_unchanged` then compares every
  watched byte with the copy taken. H1 rests on this.
- The store oracle (`struct mem_store`) keeps one immutable revision per
  transaction. A transaction is checked against the revision it extends
  (H5) and becomes readable only as part of a contiguous prefix, so
  out-of-order submissions wait for the ones before them. A sync makes a
  readable prefix durable (RETRY beyond it); a crash discards every
  revision after the last sync, or after a later readable one that the test
  names (`mem_store_crash_keep`), and every pending transaction; a reclaim frees
  revisions below its bound but the readable and durable ones. A store told to
  (`mem_store_keep_unflushed`) holds the reclaimed ones above the durable one
  for such a crash, hidden from every other call, until a sync or a crash
  leaves them below the durable one. Loads honour
  the read's count and byte bounds (FAILED when nothing fits) and copy into
  the caller's graph, so what they return outlives reclaim and crash.
  Checkpoints register the client table of their snapshot.

**`memory_cluster`** is the deterministic in-memory host. Each node is a
core in a heap arena, with a `mem_store`, an application, its outstanding
effects and its accepted leases. The test selects every action
explicitly: an event to a node (its input cloned and leased), an effect to
execute and, separately, to complete, so a write can finish before its
completion is reported; a message to deliver, drop or duplicate, by index.
`mem_node_room` and `mem_node_client_room` report room to one node's core, which
has no limit until a test sets one, nor after a restart.
`mem_node_bound_log` instead gives a node a log of so many records, and the host
then reports the room itself, before every step that may find it changed. An
APPEND takes a record for each entry, the held entries it names again too, and
whatever else its STORE changes one more. They are free again below the floor of
decisions/freeing-floor, of which only the kept versions and the readers are left
out. An op's record there is its newest one at that revision, so a tail stored
again frees the older ones. The room is what is free,
less 16 records kept back for checkpoints and starts, less 3 for each op whose
result isn't stored, divided by 4, and no more than leaves (bound − 16) / 4 such
ops: an entry's record, one to store it again, its commitment and its result
(decisions/uncommitted-tail-moves). A STORE past the bound fails the test.
Restarts keep the log, a crash what is on media, and a lost disk empties it. A
RECLAIM on such a node syncs the store through its revision first, since under
`VSR_REPLICATED` nothing else would let the log free.
`mem_node_notify` injects a completion without executing its effect. An
effect executed with a status other than OK fails without being
performed; a STORE completes only once readable, and a SYNC or CAPTURE
waits for its revision to be. A message to a dead node stays queued. Each
round of `mem_cluster_run` gives every live node a drain step if runnable
and one effect executed and completed OK, tried from a rotating start,
then delivers the oldest message whose node takes it and runs
`mem_cluster_check`; it stops when a round makes no progress or the action
budget is spent, and never advances time. A crash discards the arena, the
effects, the leases, the non-durable revisions and snapshots and resets
the application; a restart brings up a new incarnation with RECOVER.
Between the two, `mem_node_lose_disk` also discards the synced revisions and
snapshots, so the restart finds no store, and `mem_node_seed` gives the node the
seed of its later starts, which otherwise repeat the last one. Before a crash, `mem_node_flush`
makes the crash keep what the node has written so far, as a store that outlives
a replicated-mode crash does. `mem_node_crash_keep` crashes a node with a part of
that: its store ends at a revision that the test chooses, from the durable to the
readable one, as a power cut under `VSR_REPLICATED` leaves it. The snapshots
follow the rule of every crash: the durable ones stay, dropped ones too, which is
enough since no revision of a full member names one that isn't durable (H5).
Under that policy a RECLAIM follows the readable revision, so a test first has
the node keep what a crash could leave (`mem_node_keep_unflushed`, off by default,
and it outlives restarts); without it, a crash that names a revision a RECLAIM
freed aborts. The oracles still take a reclaimed revision for gone. Each one kept
is a whole copy of the log and the client table, and only a sync bounds their
number. On a node with a bounded log each RECLAIM syncs, so a crash there leaves
nothing older than the last RECLAIM's revision.
Snapshots are images captured from the application, kept per cluster and
held per node until DROP or crash. The application is pluggable through
`struct mem_application`; the default folds each command into a rolling
checksum and returns it as the result code with no result bytes.
`mem_options` gives the default options: the durable policy, 1024-byte
commands and results, 64-byte manifests; a node's output capacity starts
at 16. The oracles are H1 to H11.

**`pure_executor`** wraps any executor, counts every call, and while armed
counts each call as a violation, remembers its name and, if asked, aborts.
Arming nests. The engine's harnesses arm it around the four primitives
(`vsr_io_complete`, `vsr_io_poll`, `vsr_io_submit`, `vsr_io_prepare`) and
`io_world` also around `vsr_io_node_set`, `vsr_io_authorize` and
`vsr_io_close`, never around setup, teardown, `vsr_io_wake` or the loop
(decisions/pure-engine-primitives).

**`faulty_executor`** wraps any executor and, from one generator seeded at
init and drawn in a fixed order, injects what the executor contract
permits: `-EIO` on READ, WRITE, READV, WRITEV, FSYNC and FILES_UPDATE
completions, short counts (READ and WRITE results in whole units of the
request's alignment, plain SENDs and RECVs shortened at submission),
completions held for a few reaps, and CANCELs of receives. It never alters
bytes, `user_data` or flags, never reorders what a caller relies on (one
`user_data`, one provided buffer, a LINK chain), and never faults or
delays a LINK chain. Its `*taken` is the inner executor's, counted over the
caller's records alone, and only records taken enter its map. It reserves
one `user_data`. Its tables are fixed: a
batch over 256 records gets no submission faults, at most 1024
completions are held, and a completion whose record has left its map of
the last 4096 is only delayed. Its header states what a caller may assume
of each fault. Which records it does not shorten is
open/test-faulty-executor-coverage.

**`io_world`** is a world of up to seven nodes, each one engine over its own
executor, with up to two replicas per node. A store has the fewest slots that
an attach takes, unless the test sets `segments`. Engine, payload, replica and
tail memory sit in anonymous mappings, two banks per node, never unmapped;
streams, fault wrappers, the commands' pattern, and each lease's copied body
or results in static arrays. History tables are allocated per observed cluster
and restart number. There are up to 4096 reply records across those histories,
and eight streams per node and role.

- *Backends.* `IOW_SIM` puts every node on one simulated world
  ([sim.md](sim.md)), with virtual time and the world's network, disk and
  clock faults, and 512-byte blocks, or blocks of any power of two up to
  4096 bytes with `iow_open_sim_sized`. `IOW_URING` gives each node its own
  ring in this thread, abstract `AF_UNIX` addresses, stores with 4096-byte
  blocks and O_DIRECT in a temporary directory `iow.<pid>.XXXXXX` of the
  working directory, which `iow_close` removes, and real time.
- *Executor stack*, from the engine down: `pure_executor`, armed around
  the engine calls above (W5); a hook that applies the test's
  targeted rules (fail a matched record's completions; make it fail in the
  kernel before it runs, so that it takes no buffer, moves no byte and
  cancels its LINK chain, by giving it no descriptor, a `SOCKET` no
  family, a `CANCEL` no target or a `FILES_UPDATE` a slot beyond the
  table; or hold its completions and release them in
  order or newest first) and can refuse the engine's submissions with an
  errno until the test clears it (`iow_fail_submit`), each refused call
  first taking a prefix the test sets, rounded up to a LINK chain's end,
  with every `PROVIDE` of the batch when it takes any; optionally
  `faulty_executor`; the simulation's handle or the ring. Of the hook's
  rules, `iow_fail_kinds` fails an engine's records of chosen slot kinds
  with an errno, before they run or, where Linux would have it so, once
  they ran, and counts them; `iow_shortage` and `iow_environment` list the
  errnos of decisions/errno-classes' shortage and environment classes.
- *Application.* Each replica's caller is a digest application that answers
  every forwarded op, keeps each lease until its RELEASE, and is checked
  by W1 to W4. A test may see every REPLY it gets (`iow.reply`), and ask a
  READ barrier (`iow_read`, or `iow_read_barrier` with a barrier of its own),
  whose READ_READY it counts. Its results are 8
  bytes. Its commands are 8 bytes, the request's number, unless the test
  sets `iow.request_bytes`, up to 64 KiB and the replica's `command_bytes`
  (`iow_largest_command` gives the largest one slab carries, with the
  `message_bytes` it needs): the bytes past the number are a window of one
  shared read-only pattern at an offset drawn from the client and number,
  so they differ from request to request, every one of them folds into the
  digest, and a lease holds none of them. READ_READY checks that the
  application is at `fence.applied`, shows the fence to the test
  (`iow.read_ready`), and completes at once. An event that the
  engine's full queue refuses is submitted again at a later iteration, and
  doesn't by itself cause one. CAPTURE puts the digest in the manifest; FETCH may first pull
  the source's image over a caller stream. It records the images it holds
  and which of them a SNAPSHOT_SYNC made durable (W7).
- *A pluggable application.* `iow.application`, a `struct mem_application`
  such as `tests/lib/kv_application.c`'s, runs on each replica attached
  while it is set, with a state of its own (`app->state`) from the attach to
  the detach or `iow_close`. Every entry goes to its `apply`, with room for `result_bytes`
  and at most `IOW_RESULT_MAX` bytes, and the code and bytes it gives are
  the entry's result. The digest still folds every COMMAND and is still
  what the manifest carries, so W1, W2 and W8 hold as before. CAPTURE keeps
  the application's image in the world, under the cluster and the snapshot
  id, until `iow_close`. A replica holds an image by the record W7 checks,
  which a CAPTURE makes, or a FETCH once its stream, if any, has ended
  whole. That stream still carries the digest's pattern, which stands for
  the image's transfer. INSTALL gives the application the image of its
  checkpoint's id; at genesis, as at a crash, the state is reset.
- *Memberships.* `iow_attach` takes a replica of members 1 to a count, all
  full, at epoch 0, and `iow_reconfigure` proposes such a membership. A
  replica's id need not be its node's: for any other membership, of at most
  `IOW_MEMBERS`, 5, `iow_replica_seed` gives a replica's options a copy of it
  as their seed, between `iow_replica_options` and `iow_attach_with`, and
  `iow_reconfigure_to` proposes one. `iow_authorize` says which node speaks
  for a replica.
- *Submissions.* For requests that a client outside the harness builds,
  `iow_submit_request` copies a COMMAND with a body of at most
  `IOW_BODY_MAX` bytes and submits it, and `iow_client_query` submits a
  CLIENT_QUERY. Each returns the route of its replies in `iow.reply`. A
  refused read's reply has the cookie of `iow_read_barrier` as its route.
- *Crash and restart.* A crash closes the node's executor, abandons its
  engine without another call, as a process crash would, resets the
  application's state and drops the
  images that no SNAPSHOT_SYNC made durable (W7). While the node is down
  `iow_image_fault` can lose or damage a durable one: every INSTALL of it
  answers `NOT_FOUND` or `CORRUPT`, after another crash too, and it isn't held
  until a FETCH brings it. A restart
  builds a new executor and engine in the node's other memory bank, so a
  ring still tearing down never shares memory with its successor, and
  reapplies the world's addresses and authorizations (on rings, once the
  crashed listener's address is free). The test re-attaches with RECOVER.
- *Crash points.* In a simulation, `iow_watch` shows a callback each record
  that one node's engine submits and each completion of one. Once the
  callback says so, the loop returns right after the iteration that
  submitted the record, or before the engine reaps the completion, and the
  test crashes the node there. `iow_sync_root` fsyncs the directory of the
  store directories, whose names a crash may lose otherwise, and
  `iow_make_file` puts a file on a node's media.
- *A lost file.* In a simulation, `iow_unlink` removes a file through the
  executor of a node that is up, as a disk that lost it or an operator who
  makes room would.
- *Streams.* A request starting with `IOW_STREAM_MAGIC` names a pattern the
  source writes (seed, length, piece size, BUFFERS or FILE writes, an early
  CLOSE status or a refused SERVE); the requester checks every byte (W4).
- *The loop.* Each iteration is `include/vsr-io.h`'s, with its rule for a
  refused submission: the records not taken are kept, less the `PROVIDE`
  records when any was taken, and offered first and alone, with no
  prepare, after the engine's backoff (`vsr_io_engine_backoff`). In a
  simulation a call with no records waits it; on rings the idle wait does.
  A programming errno aborts the test.
- *Helpers* open groups, commit requests, reconfigure, and run the loop
  until a predicate holds or a span of world time passes (20 s for the
  group helpers, which then dump the nodes and abort). A test may look at
  each node right after each of its iterations (`iow.iterated`), to check
  what must hold at every moment. `IOW_TRACE=1` prints
  the simulation's trace and every iteration; on a failure `iow_dump_node` prints an engine's state.

## Failure handling

- The I/O world checks every harness call's preconditions and aborts on a
  misuse. An iteration in which the engine stays runnable for 10,000 polls,
  or 1,000 idle iterations in a row with a past deadline (a busy loop),
  dump the node and abort. `iow_dump_node` prints an engine's counters,
  peers, links, replicas and snapshots, and each core's operation slots
  and status.

## Tests

The harnesses have tests of their own:

- `tests/unit/random.c` checks the generator against the published PCG32
  reference output, and its bounded draws.
- `tests/unit/memory.c` checks the store oracle: frontiers, atomic
  revisions, out-of-order submission, crash, a crash that keeps each revision
  from the durable to the readable one, reclaim, checkpoint restore
  and the transactions it refuses. `tests/unit/memory_watch.c` checks that
  a watched or frozen graph detects each kind of change.
- `tests/unit/memory_cluster.c` checks H10's comparison of the applied
  positions: accepted while an install that took the application back awaits
  its completion, and refused at every other time. It also crashes a member of a
  replicated group that keeps a part of its unflushed revisions: reclaimed ones,
  those of a bounded log, and one whose snapshot it has dropped since. It checks
  the store and the log's space against notes taken before, and has the member
  recover to the others' history. Two isolated durable stores pin H9 and H10:
  the old tail may differ beyond S, but a different shared prefix, a different
  tail within the same number or inconsistent reports are refused.
- `tests/integration/restart.c` boots isolated simulated disks in different
  numbers to pin W1 to W3 and W8. A retried request beyond S has another op
  and result; shared digests and answers agree even when `origin` skips a
  number. A changed prefix, a collision within one number and mismatched
  survived reports are refused.
- `tests/unit/faulty_executor.c` checks the wrapper over a two-node
  simulated world: transparency at rate zero, each fault alone, a seeded
  walk that keeps exactly-once delivery and an intact byte stream, one
  test per property its review named, and `*taken` passed through, faults
  on or off, over an inner executor that takes part of a batch.
  `tests/integration/executor_conformance.c` runs it at rate zero over both
  executors (E2) and at nonzero rates (E3).
- `tests/unit/engine.c` (`test_purity`) checks the purity guard itself.
- `tests/unit/linearize.c` checks the linearizability checker over a register
  with kv's semantics: a history by hand for each rule of its header; small
  random ones that a search with neither memo nor window judges too; and
  seeded ones of 300 operations on one to three keys, made from a sequential
  execution, which pass, and fail once one result is replaced by a value never
  written.
- `tests/integration/kv_world.c` checks `io_world`'s pluggable application
  with `tests/lib/kv_application.c`: results in replies, retries and queries;
  the image of the right checkpoint after a crash, and after a fetch with and
  without a stream; the state at a READ_READY; and the submission helpers.

No test checks that the in-memory host's other oracles fire on a violation,
nor tests the rest of `tests/lib/io_world.c` apart from the tests that use
it.

## Known limits

- The fault wrapper shortens only plain SENDs, RECVs, READs and WRITEs
  (open/test-faulty-executor-coverage).
