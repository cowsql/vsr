# Testing

Covers: `tests/lib/check.h`, `tests/lib/faulty_executor.c`, `tests/lib/faulty_executor.h`, `tests/lib/io_world.c`, `tests/lib/io_world.h`, `tests/lib/memory.c`, `tests/lib/memory.h`, `tests/lib/memory_cluster.c`, `tests/lib/memory_cluster.h`, `tests/lib/pure_executor.c`, `tests/lib/pure_executor.h`, `tests/lib/random.c`, `tests/lib/random.h`
Contract: `tests/README.md` (the layers, their conventions and the scheduler profiles)
Tests: `tests/unit/memory.c`, `tests/unit/memory_watch.c`, `tests/unit/random.c`, `tests/unit/faulty_executor.c`, `tests/integration/executor_conformance.c`, `tests/unit/engine.c`

## Purpose

This doc describes how vsr is tested: the test layers, the oracles each
layer checks, the shared harnesses in `tests/lib/`, and what each layer
proves and what it leaves unproved. It also holds the validation matrix:
the obligations of [model.md](model.md) and the tests that meet them.

Other documents hold the rest:

- [tests/README.md](../../tests/README.md) says how to run each layer, the
  conventions every test follows, and the seeded scheduler's arguments,
  profile flags and failure budget. This doc links it and does not repeat
  it.
- Each test file's header comment says what that test checks and where it
  came from. `Makefile.am` lists the tests of each layer. No document keeps
  a row per test.
- [tests/regression/README.md](../../tests/regression/README.md) gives the
  conventions of regression tests,
  [tests/benchmark/README.md](../../tests/benchmark/README.md) the
  benchmark's, and [examples/README.md](../../examples/README.md) the
  examples'.
- The area docs (`core/`, `io/`, [sim.md](sim.md),
  [client.md](client.md)) name the tests that prove each area.

## Invariants

1. **Checks stay on.** Tests check with `CHECK` from `tests/lib/check.h`,
   never `assert`, so a `-DNDEBUG` build still tests. A failed check prints
   its file, line and condition and aborts.
2. **Instrumented everywhere.** `make check` builds the library, the tests
   and the examples with the same `AM_CFLAGS` and `AM_LDFLAGS`, ASan and
   UBSan on by default. Any sanitizer report fails the test.
3. **Independent oracles.** An oracle compares the code with a model it
   keeps itself: an in-memory store's revisions, a cluster-wide execution
   table, a digest history, a seeded byte pattern, or the bytes before a
   pin. It never reads the expected answer back from the code under test.
4. **Replay.** Every randomized test draws from a seed, or from its fuzz
   input, and a failure names the seed that replays it (the convention of
   `tests/README.md`). The in-memory host and the simulation have no wall
   clock, no threads and no hidden random choice, so a run over them is a
   function of its seed; traces name nodes, queues and effects by stable
   indices. Tests over real rings are the exception: their faults come from
   a seed, the kernel's timing does not.
5. **Faults stay inside the contract.** A harness injects only outcomes the
   contract it stands for allows: the scheduler fails only retryable
   operations, never the fencing ones (`tests/README.md` flag `16`); the
   in-memory store loses only what was never synced; the fault wrapper
   never alters bytes, `user_data` or flags, nor reorders completions a
   caller relies on.
6. **Liveness only within the failure model.** A test demands progress
   only once faults cease, with every member fairly scheduled and no more
   than the failure budget of `tests/README.md` unavailable. A scenario
   outside that model checks safety alone.
7. **Harnesses stay out of the library.** Nothing in `tests/lib/` is part
   of `src/libvsr.a`; tests and examples compile the harness sources they
   use. A test that calls the library links it (`unit/random`,
   `unit/memory` and `unit/memory_watch` link only their harness). No test
   includes a `.c` file of `src/`; unit tests of private modules include
   their `src/` headers.
8. **An open bug has one failing test.** A test in `XFAIL_TESTS` reproduces
   an open bug and has exactly one open record (`docs/design/README.md`
   "Open problems"). Once the bug is fixed, the test passes, Automake
   reports XPASS and `make check` fails until the fix takes it out of
   `XFAIL_TESTS`.

## How it works

### The layers

`make check` runs `TESTS`: every program of `check_PROGRAMS` (the unit,
integration, regression and seeded fuzzy layers) and the six examples. It
also builds `tests/integration/libheader.a`. `make check-unit`,
`check-integration`, `check-regression` and `check-fuzzy` run one layer.
CI runs `tools/docs check` on every pull request and, unless the pull
request changes only Markdown or `docs/`, the same programs in one Clang
build with `--enable-werror`. It uses `make check-built`, which runs the
programs that were built even when others don't compile
([development.md](../development.md)).

| Layer | Programs | Harness | Oracles |
| --- | --- | --- | --- |
| Unit | `UNIT_TESTS`, `tests/unit/` | each its own; `random`, `memory`, `pure_executor`, `faulty_executor` | its own checks; W5 in `tests/unit/engine` |
| Integration, core | `INTEGRATION_TESTS` over the in-memory host | `memory_cluster` | H1 to H10 |
| Integration, API | `api_contract`; `libheader.a` | none | its own checks; compilation |
| Integration, I/O | `uring_smoke`, `uring_refusals`, `executor_conformance` | `faulty_executor` | its own checks; E1 to E3 |
| I/O world | `engine`, `streams`, `snapshots`, `uring_faults`; `regression/compare_load_order` | `io_world` | W1 to W6 |
| Regression | `REGRESSION_TESTS`, `tests/regression/` | `memory_cluster`, `io_world` or none | the harness's, plus the test's own |
| Seeded scheduler | `FUZZY_TESTS`: `cluster`, `cluster_extended` | `tests/fuzzy/scenario.c` over `memory_cluster` | H1 to H10, S1 to S7 |
| libFuzzer | `make fuzz`: `checked`, `validation`, `cluster_fuzz`, `frame`, `entry`, `recovery` | libFuzzer | F1 to F6 |
| Benchmark | `make benchmark`: `tests/benchmark/core` | `memory_cluster` | H1 to H10, untimed; no thresholds |
| Examples | `examples/*` in `TESTS` | `memory_cluster`, `examples/kv.c` | H1 to H10, X1 |

**Unit tests** check one private module at a time. Some run the module
against a double: the core's runtime against a small protocol double
(`tests/unit/runtime.c`), the read rounds without transport or storage, the
link and stream planners in an in-memory world of modelled sockets that the
test drives as engine and kernel (`tests/unit/link.c`, copied by
`tests/unit/stream.c`), the store over a disk model that checks alignment,
never rewrites a block and tears writes at block boundaries
(`tests/unit/store.c`), and the snapshot module over a directory model whose
crash keeps only what was synced (`tests/unit/snapshot.c`).
`tests/unit/store` also runs twelve seeded walks of the store
(`tests/README.md`), the walk `tests/fuzzy/recovery` drives from fuzz
input. `tests/unit/codec` and `tests/unit/store` seed the
`frame`, `entry` and `recovery` corpora when `make fuzz` asks them to.

**Core integration tests** run real cores in the in-memory host,
`tests/lib/memory_cluster`, with scripted schedules: the test chooses each
event, delivery, execution and completion, and the host checks every one
(H1 to H10). `api_contract` drives one core through `vsr_step_many` with
hand-built events and no host, so its expectations follow from
`include/vsr.h` and `docs/vsr-api.md` alone. `tests/integration/header.c`
is compiled into `libheader.a` with no implementation linked; it checks
the public signatures and descriptor layouts.

**I/O integration tests** check the io_uring executor on a real ring
(`uring_smoke`, every opcode and flag), its refusal of kernels it cannot
run on (`uring_refusals`, emulated under seccomp), and the executor
contract over both executors (`executor_conformance`): one body of
scenarios over the simulation, the ring as three columns (default, SQPOLL,
NAPI), and both through the fault wrapper. Each conformance scenario runs
in a forked child. A ring-dependent program exits 77, a skip, when no ring
can be made.

**The I/O world** composes the whole stack: real engines, cores and stores,
driven through `vsr-io.h`'s loop as a caller would, on the nodes of one
seeded simulated world or on one real ring per node (`uring_faults`). The
test scripts the scenario; the world's seed sets latencies and faults, and
each of these tests reads `IOW_SEED` to pick another. No seeded scheduler explores engine-level
schedules (open/test-io-cluster-scheduler).

**Regression tests** each reproduce one bug found by review, a campaign or
a fuzzer, in a minimal scenario, under the harness that found it. Their
conventions are in [tests/regression/README.md](../../tests/regression/README.md).

**The seeded scheduler**, `tests/fuzzy/scenario.c`, takes every
nondeterministic decision as one bounded choice from a source:
`tests/fuzzy/cluster` draws them from `tests/lib/random` (stream 54),
`tests/fuzzy/cluster_fuzz` from a libFuzzer byte stream. A run picks three
to five members (`f` is two with five, else one), whether the last is a
witness, the durability policy and the limits (one to sixteen operations,
a log cache and batch of one to eight entries, and per node a client cache
of one to four, `work_per_step` 1..16 and output capacity 1..4), then takes
`STEPS` random actions, checking safety after each, and ends with the
liveness check (S6). Every command it submits is 32 bytes in two spans. The profile flags of
`tests/README.md` add warm starts, minimum budgets, partitions, harsh
crashes, I/O faults, membership changes and reads. `make check` runs
`cluster` (32 seeds, profile 0) and `cluster_extended` (16 seeds, profile
93), each 600 steps; "Campaigns" below covers the rest.

**libFuzzer targets** need a build configured with `--enable-fuzzing`;
`make fuzz` seeds the corpora, then runs each target for `FUZZ_RUNS`
executions (10,000 by default) under ASan and UBSan. Corpora and artifacts
stay in the build tree.

**The benchmark** is in `EXTRA_PROGRAMS`, not `TESTS`. It runs clusters of
the in-memory host and times only `vsr_step`, wrapped at link time
(`-Wl,--wrap=vsr_step`); the host's cloning, copies and oracles fall
outside the timed interval. It has no thresholds.

**The examples** are narrated walkthroughs over the in-memory host with the
key-value application of `examples/kv.c`. `make check` runs them as tests.

### What each layer proves

| Layer | Proves | Does not prove |
| --- | --- | --- |
| Unit | Each module's own contract, edge values and failure paths, in isolation | That modules compose; that a double behaves like the real protocol or kernel |
| Core integration | The core's behaviour over scripted scenarios, with every operation it issues checked by the host's oracles | Behaviour on real storage, network or time; schedules no test scripted |
| API conformance | The documented contract of `include/vsr.h`, independent of any host | Behaviour of a replicated group |
| I/O integration | The ring executor on this kernel; the executor contract identically over the simulation and the ring | Kernels other than the runner's; the rows that skip (open/test-ring-conformance-skips); NAPI on a device (open/test-uring-napi-device) |
| I/O world | The engine, store, links, streams and snapshots composed with real cores, exactly once and on one history, over the simulation and over real rings | Unscripted engine schedules (open/test-io-cluster-scheduler); the client library against engines |
| Regression | Each reproduced bug stays fixed, or stays reproduced while open | Anything beyond its scenario |
| Seeded scheduler | Safety under random schedules and faults, and convergence once faults cease, for the seeds and profiles run | Correctness beyond the seeds explored; real I/O; flags `2` and `32` in `make check` (they run in campaigns) |
| libFuzzer | The validator, the checked arithmetic, the decoders, recovery and the scheduler take arbitrary input without a crash, and agree with their oracles | Anything in `make check` or CI: `make fuzz` runs by hand |
| Benchmark | Nothing: it measures | Any performance bound (open/test-core-measurement) |
| Examples | The documented walkthroughs run as narrated | Coverage beyond them |

### Oracles

Oracles are numbered by harness so tests and comments can cite them, for
example "oracle H4".

**In-memory host** (`tests/lib/memory_cluster.c`, over `tests/lib/memory.c`).
H1 to H9 run inside every call that steps a core or executes or completes
an effect; H10 runs after every round of `mem_cluster_run`, after every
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
  hard state never going back in commitment, view or epoch, a checkpoint
  at or below the commitment, a client's result never changing. A full
  member publishes, restores or sends a CHECKPOINT only for a snapshot it
  holds, durably under the durable policy, and recovers only one it holds
  durably.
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
  incarnation holds.
- **H8 Offers.** A DO_VIEW_CHANGE, START_VIEW, RECOVERY_RESPONSE, NEW_STATE,
  LOG or STATE_UNAVAILABLE describes exactly one retained revision of the
  sender's own store and incarnation: its range, commitment, views, epoch,
  checkpoint and every entry it carries. State chunks are contiguous.
- **H9 Execution.** Each node applies entries in op order. Across the
  cluster and across crashes, a request (client, number) executes at one op
  with one result; an EXECUTED reply reports that op and result; a
  STALE_REQUEST answers only a number below the client's latest issued one.
- **H10 Histories.** The entries each node applied, and the committed
  entries its store's revisions hold, agree with every other node's on
  their common prefix and with each other; neither history is ever
  truncated, so a replay after a crash must repeat it. Each live core's
  status agrees with the host: applied, stored and durable positions within
  the host's, outstanding operations and leases equal to its counts.

**Seeded scheduler** (`tests/fuzzy/scenario.c`), after every action:

- **S1 No failure.** No live member latches a failure.
- **S2 One primary.** Two NORMAL members in the same epoch and view name
  the same primary.
- **S3 Commitment never goes back.** A member's committed position never
  decreases within an incarnation. After a restart finishes recovery, it
  is at least the floor recorded at the crash: the durable hard state's
  commitment, or under the replicated policy the highest position `f + 1`
  other members reported committed.
- **S4 Read fences.** A fence comes from the node that admitted its read
  and satisfies `min_op`; a linearizable one covers the commitment at
  admission and comes from the primary of its epoch and view.
- **S5 Replies.** No command reply answers a number its client has not
  issued. A successful CHECK_EPOCH certifies that no live current member is
  NORMAL and STEADY in an earlier epoch.
- **S6 Convergence.** Once faults cease (partitions healed, restartable
  members restarted), a new request commits within 1000 rounds and every
  member reaches the state `tests/README.md` "Failure budget" requires.
- **S7 Quiescence.** Every fair run of the host settles within 100,000
  actions.

**I/O world** (`tests/lib/io_world.c`), as each operation arrives:

- **W1 Apply order.** Each replica's APPLY batch continues at its applied
  op plus one.
- **W2 One history.** Every COMMAND folds into the application's 64-bit
  digest. For each cluster the digest after an op below 8192 is the same
  on every replica that reaches it, at APPLY and at INSTALL; CAPTURE finds
  the application at the checkpoint's op.
- **W3 Exactly once.** An EXECUTED reply with an 8-byte result carries the
  digest at its op (an empty one, a control entry's, is not compared), and
  every reply to one (cluster, client, number) carries the same op and
  result.
- **W4 Stream bytes.** A DATA op that breaks its stream's offset or the
  seeded pattern marks the requester's stream (`mismatch`), which the test
  checks; WRITTEN ops arrive in write order; an application's FETCH
  completes OK only with its whole image, else RETRY.
- **W5 Purity.** No executor call is made inside an armed engine call
  (`tests/lib/pure_executor`, decisions/pure-engine-primitives); the
  first one aborts with its name.
- **W6 Idle replicas.** Where a test asks (`iow_check_idle_replica`), a
  replica has no outstanding operation or lease.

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
- **F6** `cluster_fuzz`: H1 to H10 and S1 to S7 under schedules the fuzzer
  chooses.

**Examples:** **X1.** Each example `CHECK`s the protocol state it narrates.

### The harnesses

**`check.h`** defines `CHECK(condition)`: active under `NDEBUG`, it prints
the file, line and condition to standard error and aborts.

**`random`** is PCG XSH-RR 64/32 with explicit modular arithmetic, so a
(seed, stream) pair gives the same output on every C11 target.
`test_random_bounded` draws without bias by rejection. It serves the
scheduler, the fault wrapper and the unit tests' random walks; no
randomness enters the core.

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
  revision and pending transaction after the last sync; a reclaim frees
  revisions below its bound but the readable and durable ones. Loads honour
  the read's count and byte bounds (FAILED when nothing fits) and copy into
  the caller's graph, so what they return outlives reclaim and crash.
  Checkpoints register the client table of their snapshot.

**`memory_cluster`** is the deterministic in-memory host. Each node is a
core in a heap arena, with a `mem_store`, an application, its outstanding
effects and its accepted leases. The test selects every action
explicitly: an event to a node (its input cloned and leased), an effect to
execute and, separately, to complete, so a write can finish before its
completion is reported; a message to deliver, drop or duplicate, by index.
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
Snapshots are images captured from the application, kept per cluster and
held per node until DROP or crash. The application is pluggable through
`struct mem_application`; the default folds each command into a rolling
checksum and returns it as the result code with no result bytes.
`mem_options` gives the default options: the durable policy, 1024-byte
commands and results, 64-byte manifests; a node's output capacity starts
at 16. The oracles are H1 to H10.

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
delays a LINK chain. It reserves one `user_data`. Its tables are fixed: a
batch over 256 records gets no submission faults, at most 1024
completions are held, and a completion whose record has left its map of
the last 4096 is only delayed. Its header states what a caller may assume
of each fault. Which records it does not shorten is
open/test-faulty-executor-coverage.

**`io_world`** is a world of up to five nodes, each one engine over its own
executor, with up to two replicas per node. Engine, payload, replica and
tail memory sit in anonymous mappings, two banks per node, never unmapped;
streams and fault wrappers in static arrays. It tracks up to eight
clusters, 1024 reply records and eight streams per node and role.

- *Backends.* `IOW_SIM` puts every node on one simulated world
  ([sim.md](sim.md)), with virtual time and the world's network, disk and
  clock faults, and 512-byte blocks. `IOW_URING` gives each node its own
  ring in this thread, abstract `AF_UNIX` addresses, stores with 4096-byte
  blocks and O_DIRECT in a temporary directory `iow.<pid>.XXXXXX` of the
  working directory, which `iow_close` removes, and real time.
- *Executor stack*, from the engine down: `pure_executor`, armed around
  the engine calls above (W5); a hook that applies the test's
  targeted rules (fail a matched record, make it fail in the kernel so its
  LINK chain is cancelled, or hold its completions and release them in
  order or newest first) and can fail a submission; optionally
  `faulty_executor`; the simulation's handle or the ring.
- *Application.* Each replica's caller is a digest application that answers
  every forwarded op, keeps each lease until its RELEASE, and is checked
  by W1 to W4. Its commands and results are 8 bytes; READ_READY completes
  at once. CAPTURE puts the digest in the manifest; FETCH may first pull
  the source's image over a caller stream.
- *Crash and restart.* A crash closes the node's executor and abandons its
  engine without another call, as a process crash would; a restart builds
  a new executor and engine in the node's other memory bank, so a ring
  still tearing down never shares memory with its successor, and reapplies
  the world's addresses and authorizations (on rings, once the crashed
  listener's address is free). The test re-attaches with RECOVER.
- *Streams.* A request starting with `IOW_STREAM_MAGIC` names a pattern the
  source writes (seed, length, piece size, BUFFERS or FILE writes, an early
  CLOSE status or a refused SERVE); the requester checks every byte (W4).
- *Helpers* open groups, commit requests, reconfigure, and run the loop
  until a predicate holds or a span of world time passes (20 s for the
  group helpers, which then dump the nodes and abort). `IOW_TRACE=1` prints the simulation's trace and
  every iteration; on a failure `iow_dump_node` prints an engine's state.

### Validation obligations

Safety is checked after each simulated action. Eventual progress is checked
once faults cease and fair delivery and execution resume, within the failure
model of `tests/README.md` "Seeded cluster scheduler". A seeded run prints
its seed and configuration before it executes (a campaign prints only a
failing seed's), and its replay command reproduces it exactly.

The fault matrix includes message loss, duplication and reordering;
partitions; concurrent view changes and recovery; crashes at storage and
snapshot boundaries; reordered effect completions; stale read rounds;
disjoint epoch handoff; witness promotion and demotion; cache eviction;
maximum payloads; small capacities; numeric limits; malformed input; and
shutdown under saturation. Regression tests keep minimal reproductions of
the failures found.

The compiler, sanitizer, static-analysis and distribution checks of
[development.md](../development.md) are part of validation.

### Coverage of the validation matrix

The matrix combines the last paragraph of [model.md](model.md) "Memory,
scheduling, and failure" with the fault matrix above. "Scheduler" is
`tests/fuzzy/scenario.c` with its profile flags. The host oracles H1 to H10
run on every action of every scheduler run and of every test over
`tests/lib/memory_cluster`.

| Obligation | Coverage | Where |
| --- | --- | --- |
| Message loss, duplication, reordering | Covered | Scheduler, every profile (`drop`, `duplicate`, `deliver` actions) |
| Partitions | Covered | Scheduler flag `4` |
| Concurrent view changes and recovery; recovery during view change | Covered | Scheduler flag `8` (crashes in VIEW_CHANGE, RECOVERING, TRANSITIONING, up to `f` down); `view_change_edges` (`recovering_primary`, `restart_while_recovering`, `skew_and_interrupt`); `transitions`; regressions `review_epoch_recovery_vote`, `epoch_announcement_recovery` |
| Crash injection at transaction and checkpoint boundaries | Covered | `lifecycle` `append_crashes` (crash before the STORE executes, after it is readable but unacknowledged, after it is durable but unacknowledged) and `snapshot_crashes` (four stages around CAPTURE and SNAPSHOT_SYNC); scheduler crashes at any action, with the host discarding non-durable revisions and snapshots (`mem_store_crash`) |
| Reordered effect completions | Covered | Scheduler separates `execute` from `complete` and picks effects at random; `normal_contract` `reversed_stores` |
| Stale read rounds and read probes | Covered | Scheduler flag `64` with oracles H4 and S4; `reads` (`quorum_and_application_fence`, `backup_causal_and_deadline`) |
| I/O faults | Covered | Scheduler flag `16`; `lifecycle` `failure_matrix` (every operation with every status); `failures`; `checkpoints` `capture_retry_and_stop` |
| Disjoint epoch handoff | Covered | `epochs` `disjoint`; `examples/epochs`; scheduler flag `32` (disjoint successor of warmed learners) |
| Witness promotion and demotion | Covered | `epochs` `promotion` and `same_members` (the demoted member keeps its donor image and executes nothing as a witness); scheduler flag `32` role swap |
| Demotion during disjoint handoff | Partially | Separate proposals only (open/test-demotion-in-disjoint-handoff) |
| Duplicate CHECK_EPOCH requests across redirects | Covered | Scheduler flag `32` (`CHECK_EPOCH` resubmitted with the same identity through redirects, oracle S5); `epochs` `same_members`; `clients` `routing` |
| Cache eviction | Covered | `client_cache_entries = 1` in `replication`, `normal_contract`, `epochs`, `clients`, `capture`, `checkpoints`, `failures`; scheduler varies client and log cache sizes; `offers` `eviction`; regressions `pressure_reload`, `lagging_reload` |
| Maximum-size commands and manifests under completion backpressure | Covered | `clients` `payload_backpressure` (maximum commands with APPLY held); `audit` `exact_apply_reservation`; `capture` `manifest_at_limits`; scheduler flag `2` |
| Maximum-size results | Partially | The planner reserves `batch_entries * result_bytes` (`api_contract`, `unit/layout`); no result fills `result_bytes` (open/test-maximum-size-results) |
| Small capacities | Covered | `normal_contract` `minimum_capacity`, `lagging_peers_minimum_cache`; scheduler flag `2` (exact minimum lease and payload budgets), one to sixteen operations, `work_per_step` 1..16, output capacity 1..4 |
| Numeric limits | Covered | `unit/validate`, `unit/layout`, `api_contract` (`UINT64_MAX` limits and timeouts); `view_change_edges` `view_domain_exhausted`; `failures` and `unit/runtime` (`VSR_FAILURE_EXHAUSTED`) |
| Malformed input | Covered | `unit/validate`; `fuzzy/validation` under `make fuzz`; `api_contract`; `lifecycle` `completion_validation` |
| Shutdown under saturation | Covered | `lifecycle` `stop_under_saturation`; `api_contract` `test_backpressure_stop`; `offers` `stop_while_serving` |
| Ownership accounting under small arenas and saturated queues | Covered | H1 and H2 on every step, H10 after every scheduler action; `api_contract` `test_ownership`, `test_backpressure_release`; `offers` `saturation`; scheduler flag `2` |
| Checkpoint restore with a suffix larger than one transaction | Covered | `checkpoints` (retained suffix exceeding cache and transaction size, both policies, restart in durable mode); `transitions` `interrupted_transfer_preserves_suffix` |
| Storage prerequisites and buffer immutability | Covered | H5 and H6 at issuance, H1 on every action |
| Measurement of allocation, throughput, and latency | Partially | `make benchmark` reports arena bytes, step counts, core nanoseconds per request, and p50/p99 step latency; CI does not run it (open/test-core-measurement) |
| Measurement of copying and cache behavior | Not covered | open/test-core-measurement |
| Large commands with small manifests | Partially | The scheduler's default limits (1024-byte commands and results, 64-byte manifests), but every command it submits is 32 bytes |
| Small commands with large manifests | Not covered | open/test-size-configuration-campaigns |

### Campaigns

`tests/fuzzy/cluster` runs as a campaign when given a trailing `SEEDS`
argument (`tests/README.md` "Seeded cluster scheduler"): it prints the
header and replay command of each failing seed and a pass/fail summary, and
exits nonzero on any failure. Replay one seed with `trace` in place of
`quiet`.

`make check` runs only profiles 0 and 93. The campaigns below exercise
flags `2` and `32`, and more seeds and steps, outside `make check` to bound
its time. Rerun them, from a build directory, after a change to the core
(`src/*.c`):

| Command (`./tests/fuzzy/cluster ...`) | Seeds |
| --- | --- |
| `1 1 600 quiet 127 200` | 200 |
| `1 1 2000 quiet 127 32` | 32 |
| `1 1 600 quiet 34 100` | 100 |
| `1 1 2000 quiet 2 32` | 32 |
| `1 1 600 quiet P 32` for `P` in 2, 3, 32, 127 | 32 each |
| `1000 1 600 quiet P 1000` for `P` in 2, 3, 6, 7 | 1000 each |
| `1 1 2000 quiet P 150` for `P` in 6, 7 | 150 each |

A failing seed becomes a regression test. Until one fixes it, it is an open
record (`docs/design/README.md` "Open problems").

## Edges

- **Simulation** ([sim.md](sim.md)). The I/O world's `IOW_SIM` backend,
  the conformance suite's simulation column and the engine's unit test run
  on `vsr-sim.h`'s world. The world supplies the virtual clock, the
  network, disk and clock faults and the crash model; its own ownership
  checks (the bytes a record reads, and provided buffers, checksummed
  until they come back) abort the test. `pure_executor` and
  `faulty_executor` wrap its executor handle like any other.
- **I/O layer** (`docs/design/io/`). The engine's purity rule, which W5
  enforces, and its loop are in [io/engine.md](io/engine.md); the executor
  contract the conformance suite checks and the fault wrapper keeps is in
  [io/uring.md](io/uring.md); the store's recovery, which F5 and the store's
  walks check, in [io/store-format.md](io/store-format.md); the decoders F3
  and F4 fuzz in [io/codec.md](io/codec.md); the streams and snapshots the
  I/O world drives in [io/stream.md](io/stream.md) and
  [io/snapshot.md](io/snapshot.md).
- **Core** (`docs/design/core/`). The host drives cores only through
  `include/vsr.h`; the ownership, lease and STOPPED rules H1 and H2 check
  are in [core/overview.md](core/overview.md), the read fences of H4 and S4
  in [core/reads.md](core/reads.md), the validation F2 fuzzes in
  [core/validate.md](core/validate.md). Of the harnesses, only
  `tests/lib/io_world.c` reads private state: through `src/internal.h` and
  `src/io/engine.h` it prints a core's operation slots and an engine's
  links, replicas and snapshots when a test fails.
- **Client** ([client.md](client.md)). `tests/unit/client.c` tests the
  client bookkeeping alone; no harness here drives it.
- **Examples.** The examples link the in-memory host and plug
  `examples/kv.c` into it through `struct mem_application`.
- **Build.** `Makefile.am` lists each layer's programs, the harness
  sources each one compiles and `XFAIL_TESTS`;
  [development.md](../development.md) gives the other checks (lint,
  analysis, Valgrind, coverage, `make distcheck`) and CI.

## Failure handling

- A failed `CHECK` or oracle prints where and what failed, and aborts; the
  program fails. Automake's parallel harness records each program's output
  in its `.log` file and the summary in `test-suite.log`; CI prints the
  latter.
- A seeded scheduler run prints its configuration header first, so a
  failure names its seed and profile; on a latched failure it prints the
  failing node's state, and on a failed S6 every node's state and the
  membership. In campaign mode a SIGABRT handler resumes at the
  next seed after printing the seed's header and replay command. A
  campaign with a failure exits 1 after its summary, without the leak
  checker.
- The conformance suite runs each scenario in a forked child and reports
  PASS, FAIL or SKIP per factory and scenario; an abort fails that scenario
  alone.
- A program that cannot run on this machine exits 77, which Automake
  counts as a skip: the ring-dependent integration tests when no ring can
  be made, `uring_refusals` without seccomp user notification.
- The I/O world checks every harness call's preconditions and aborts on a
  misuse. An iteration in which the engine stays runnable for 10,000 polls,
  or 1,000 idle iterations in a row with a past deadline (a busy loop),
  dump the node and abort. `iow_dump_node` prints an engine's counters,
  peers, links, replicas and snapshots, and each core's operation slots
  and status.
- libFuzzer writes a crashing input to `tests/fuzzy/artifacts/`; the
  target that produced it replays it.

## Tests

The harnesses have tests of their own:

- `tests/unit/random.c` checks the generator against the published PCG32
  reference output, and its bounded draws.
- `tests/unit/memory.c` checks the store oracle: frontiers, atomic
  revisions, out-of-order submission, crash, reclaim, checkpoint restore
  and the transactions it refuses. `tests/unit/memory_watch.c` checks that
  a watched or frozen graph detects each kind of change.
- `tests/unit/faulty_executor.c` checks the wrapper over a two-node
  simulated world: transparency at rate zero, each fault alone, a seeded
  walk that keeps exactly-once delivery and an intact byte stream, and one
  test per property its review named.
  `tests/integration/executor_conformance.c` runs it at rate zero over both
  executors (E2) and at nonzero rates (E3).
- `tests/unit/engine.c` (`test_purity`) checks the purity guard itself.

No test checks that the in-memory host's oracles fire on a violation,
nor tests `tests/lib/io_world.c` apart from the tests that use it.

## Known limits

- No seeded scheduler drives engines, and no test runs the client library
  against them (open/test-io-cluster-scheduler).
- Tests over real rings do not replay: their faults come from a seed, the
  kernel's timing does not.
- Some conformance rows skip on the ring (open/test-ring-conformance-skips),
  and NAPI is never polled on a device (open/test-uring-napi-device).
- The fault wrapper shortens only plain SENDs, RECVs, READs and WRITEs
  (open/test-faulty-executor-coverage).
- The step loop's skip after a blocked MESSAGE is never reached
  (open/test-engine-input-blocked-skip).
- The scheduler's commands are 32 bytes, so under its default limits no
  command is large.
- Demotion during disjoint handoff, maximum-size results and manifests
  larger than commands are not covered
  (open/test-demotion-in-disjoint-handoff, open/test-maximum-size-results,
  open/test-size-configuration-campaigns).
- The benchmark has no thresholds, CI does not run it, and copying and
  cache behaviour are not measured (open/test-core-measurement).
- CI runs neither `make fuzz` nor the campaigns.
