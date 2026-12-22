# Testing

Covers: nothing; [harnesses.md](harnesses.md) covers the harnesses and links this doc.
Contract: `tests/README.md` (the layers, their conventions and the scheduler profiles)
Tests: [harnesses.md](harnesses.md) names the harnesses' own tests.

## Purpose

This doc describes how vsr is tested: the test layers, and what each layer
proves and what it leaves unproved. It also holds the validation matrix:
the obligations of [model.md](model.md) and the tests that meet them.

Other documents hold the rest:

- [harnesses.md](harnesses.md) holds the oracles each layer checks and the
  shared harnesses in `tests/lib/`.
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
  benchmark's, and
  [tests/walkthroughs/README.md](../../tests/walkthroughs/README.md) the
  walkthroughs', and [tests/jepsen/README.md](../../tests/jepsen/README.md)
  says how to run the Jepsen test and what it needs.
- The area docs (`core/`, `io/`, [sim.md](sim.md),
  [client.md](client.md)) name the tests that prove each area.

## Invariants

1. **Checks stay on.** Tests check with `CHECK` from `tests/lib/check.h`,
   never `assert`, so a `-DNDEBUG` build still tests. A failed check prints
   its file, line and condition and aborts.
2. **Instrumented everywhere.** `make check` builds the library and the
   tests with the same `AM_CFLAGS` and `AM_LDFLAGS`, ASan and UBSan on by
   default. Any sanitizer report fails the test.
3. **Independent oracles.** An oracle compares the code with a model it
   keeps itself: an in-memory store's revisions, a cluster-wide execution
   table, a digest history, a seeded byte pattern, or the bytes before a
   pin. It never reads the expected answer back from the code under test.
4. **Replay.** Every randomized test draws from a seed, or from its fuzz
   input, and a failure names the seed that replays it (the convention of
   `tests/README.md`). The in-memory host and the simulation have no wall
   clock, no threads and no hidden random choice, so a run over them is a
   function of its seed; traces name nodes, queues and effects by stable
   indices. Tests over real rings are one exception: their faults come from
   a seed, the kernel's timing does not. The Jepsen layer is the other: its
   load is random and no seed replays a run, so it keeps the history and the
   logs instead.
5. **Faults stay inside the contract.** A harness injects only outcomes the
   contract it stands for allows: the scheduler fails only retryable
   operations, never the fencing ones (`tests/README.md` flag `16`), and
   fails every SEND to a dead member, as a real host does; the in-memory
   store loses only what was never synced; the fault wrapper never alters
   bytes, `user_data` or flags, nor reorders completions a caller relies on.
6. **Liveness only within the failure model.** A test demands progress
   only once faults cease, with every member fairly scheduled and no more
   than the failure budget of `tests/README.md` unavailable. A scenario
   outside that model checks safety alone.
7. **Harnesses stay out of the library.** Nothing in `tests/lib/` is part
   of `src/libvsr.a`; tests compile the harness sources they use. A test
   that calls the library links it (`unit/random`, `unit/memory`,
   `unit/memory_watch` and `unit/linearize` link only harnesses). No test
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
integration, regression, seeded fuzzy and walkthrough layers). It also builds
`tests/integration/libheader.a`. `make check-unit`, `check-integration`,
`check-regression`, `check-fuzzy` and `check-walkthroughs` run one layer.
CI runs `tools/docs check` on every pull request and, unless the pull
request changes only Markdown or `docs/`, the same programs in one Clang
build with `--enable-werror`. It runs the programs that were built even
when others don't compile ([development.md](../development.md)).
Outside that build, `.github/workflows/jepsen.yml` runs the example without
faults on all but docs-only pull requests. `jepsen-faults.yml` runs it with
faults on pull requests touching `examples/`, `tests/jepsen/` or a Jepsen
workflow. Both also run nightly and by hand.

The H, S, W, E, F and X oracles that this doc cites are in
[harnesses.md](harnesses.md) "Oracles".

| Layer | Programs | Harness | Oracles |
| --- | --- | --- | --- |
| Unit | `UNIT_TESTS`, `tests/unit/` | each its own; `random`, `memory`, `pure_executor`, `faulty_executor`, `linearize` | its own checks; W5 in `tests/unit/engine` |
| Integration, core | `INTEGRATION_TESTS` over the in-memory host | `memory_cluster` | H1 to H11 |
| Integration, API | `api_contract`; `libheader.a` | none | its own checks; compilation |
| Integration, I/O | `uring_smoke`, `uring_shared`, `uring_refusals`, `executor_conformance` | `uring_executor`, `faulty_executor` | its own checks; E1 to E3 |
| I/O world | `engine`, `streams`, `snapshots`, `crash_points`, `restart`, `log_room`, `full_disk`, `uring_faults`, `kernel_refusals`, `kv_world`; `regression/compare_load_order`, `regression/completion_priority`, `regression/kv_small_replies`, `regression/partition_heal` | `io_world` | W1 to W8 |
| Regression | `REGRESSION_TESTS`, `tests/regression/` | `memory_cluster`, `io_world` or none | the harness's, plus the test's own |
| Seeded scheduler | `cluster`, `cluster_extended`, `cluster_late_votes`, `cluster_late_membership`, `cluster_room` of `FUZZY_TESTS` | `tests/fuzzy/scenario.c` over `memory_cluster` | H1 to H11, S1 to S7 |
| Seeded I/O scheduler | `iocluster` of `FUZZY_TESTS` ([iocluster.md](iocluster.md)) | `tests/fuzzy/iocluster.c` over `io_world`; `linearize` | I1 to I11, W1 to W5, W7, W8 |
| libFuzzer | `make fuzz`: `checked`, `validation`, `cluster_fuzz`, `frame`, `entry`, `recovery` | libFuzzer | F1 to F6 |
| Benchmark | `make benchmark`: `tests/benchmark/core` | `memory_cluster` | H1 to H11, untimed; no thresholds |
| Walkthroughs | `WALKTHROUGH_TESTS`, `tests/walkthroughs/` | `memory_cluster`, `kv_application` | H1 to H11, X1 |
| Jepsen | `examples/kv-loopback`; `tests/jepsen/` | `examples/kv` as real processes; `tests/jepsen/cluster` | the script's expected answers; Elle's list-append, and the run's own checks |

**Unit tests** check one private module at a time. Some run the module
against a double: the core's runtime against a small protocol double
(`tests/unit/runtime.c`), the read rounds without transport or storage, the
link and stream planners in an in-memory world of modelled sockets that the
test drives as engine and kernel (`tests/unit/link.c`, copied by
`tests/unit/stream.c`), the store over a disk model that checks alignment and
that no block gets other bytes, tears writes at block boundaries, and drops
what a failed flush was to cover (`tests/unit/store.c`), and the snapshot module over a directory model whose
crash keeps only what was synced (`tests/unit/snapshot.c`).
`tests/unit/store` also runs twelve seeded walks of the store
(`tests/README.md`), the walk `tests/fuzzy/recovery` drives from fuzz
input. `tests/unit/codec` and `tests/unit/store` seed the
`frame`, `entry` and `recovery` corpora when `make fuzz` asks them to.

**Core integration tests** run real cores in the in-memory host,
`tests/lib/memory_cluster`, with scripted schedules: the test chooses each
event, delivery, execution and completion, and the host checks every one
(H1 to H11). `api_contract` drives one core through `vsr_step_many` with
hand-built events and no host, so its expectations follow from
`include/vsr.h` and `docs/vsr-api.md` alone. `tests/integration/header.c`
is compiled into `libheader.a` with no implementation linked; it checks
the public signatures and descriptor layouts.

**I/O integration tests** check the translation kit on a real ring
(`uring_smoke`, every opcode and flag). `uring_shared` drives a ring of
its own and mixes native entries between engine batches. `uring_refusals`
scripts failing and short enters through the Linux test driver's enter
hook on a real ring, distinguishing records placed from SQEs consumed and
checking that a split chain stops further submission. The kit does not
probe the kernel. `executor_conformance` runs one body of scenarios over
the simulation, the ring as three columns (default, SQPOLL, NAPI), and both
through the fault wrapper. Each conformance scenario runs in a forked
child. A ring-dependent program exits 77, a skip, when no ring can be made.

**The I/O world** composes the whole stack: real engines, cores and stores,
driven by the harness through the four engine primitives, on the nodes of one
seeded simulated world or on one real ring per node (`uring_faults`). The
test scripts the scenario; the world's seed sets latencies and faults.
The I/O world integration programs read `IOW_SEED` to pick another. `crash_points`
scripts one run, then repeats it for each record one engine submits and
each completion, and crashes the node there. `restart` crashes a member,
damages or removes its files and starts it again. `completion_priority`
checks that a retained request cannot block the APPLY completion it needs,
or STOP for another replica on the same engine. The seeded I/O scheduler,
`tests/fuzzy/iocluster`, explores engine-level schedules from a seed
([iocluster.md](iocluster.md)).

`kernel_refusals` sweeps the shortage and environment errnos of
decisions/errno-classes, written from that table in `io_world`
(`iow_shortage`, `iow_environment`), over a group of three engines in the
simulation. For each, the hook fails every node's link, listener and
slot-clear records for 300 ms of world time, with `io_world`'s
`iow_fail_kinds`, which the seeded I/O scheduler's flag 1024 shares, then
refuses the engine submissions of the primary's node and of every node,
with nothing taken and with a prefix up to a chain's end. At every iteration no engine
has stopped and `waiting` shows no shortage; after each span the group
commits a new request and the answers match the history. With the dial
side failing, with the listeners failing too, and with every node cut off,
each held until the backoff reaches its cap, every node is linked to every
peer again within `dial_timeout_ns + (connect_backoff_ns << 4)` plus one
fault-free dial's round trips (plus the listener's own capped backoff when
listeners failed), and the program prints the times. A programming errno on
a listener's setup stops that engine alone. It leaves unproved: the store's
and the snapshot module's records and `PROVIDE`, which keep their own
classes; refusals on a real ring; a RECV refused `ENOBUFS` while the
buffer ring holds buffers, an `ACCEPT` refused `ECONNABORTED` before it
ran, and a teardown whose `SHUTDOWN` and `CANCEL` both never ran
(open/link-teardown-refused), which the hook can make but Linux is not
known to; other span lengths, seeds and group sizes.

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
liveness check (S6). An action that executes or completes a SEND gives it
RETRY whenever its destination is dead, and once in 32 otherwise; the fair
runs of `mem_cluster_run`, in the warm start and the liveness check,
complete every SEND OK. Every command it submits is 32 bytes in two spans.
The profile flags of `tests/README.md` add warm starts, minimum budgets,
partitions, harsh crashes, I/O faults, membership changes, reads, late
votes, stores short of room and logs that fill up. `make check` runs `cluster` (32 seeds, profile
0), `cluster_extended` (16 seeds, profile 93), `cluster_late_votes` (16 seeds,
profile 128), `cluster_late_membership` (2 seeds, profile 160) and
`cluster_room` (16 seeds, profile 861), each 600 steps; "Campaigns"
below covers the rest.

A vote that outlives its sender's crash does harm only after a long and
exact schedule: the sender recovers below the view it voted for, commits
there, and the primary of that view still gathers votes. Flag `128` therefore
keeps such messages in flight and steers: one event in three looks at the
members and takes the next step of that schedule, always one that the
network, the clocks or the failure budget allow. With the round's nonce no
longer compared in `receive_do_view_change`, about one seed in five fails at
profile 128 and 600 steps, with three members and, far more seldom, with five,
in both durability modes. The comparison of the run matters only with five
members, in a schedule the flag has not found; `tests/regression/late_vote`
pins it.

**libFuzzer targets** need a build configured with `--enable-fuzzing`;
`make fuzz` seeds the corpora, then runs each target for `FUZZ_RUNS`
executions (10,000 by default) under ASan and UBSan. Corpora and artifacts
stay in the build tree.

**The benchmark** is in `EXTRA_PROGRAMS`, not `TESTS`. It runs clusters of
the in-memory host and times only `vsr_step`, wrapped at link time
(`-Wl,--wrap=vsr_step`); the host's cloning, copies and oracles fall
outside the timed interval. It has no thresholds.

**The walkthroughs** are narrated programs over the in-memory host with the
key-value application of `tests/lib/kv_application.c`. Each shows one feature
of the core to a reader and checks the state it narrates.

**The Jepsen layer** runs `examples/kv`, an application of the public API, as
the processes a user would run, built with ASan and UBSan. `make check` has no
part of it (decisions/examples-outside-make-check).

- `examples/kv-loopback` starts three servers on loopback addresses, gives a few
  clients transactions whose answers it knows, limits and syntax errors among
  them. It also checks restart with and without a replica's log. Only an
  explicit `kv recover` brings back an existing member; `serve` is for new
  groups, not empty replacement disks. After killing one member and appending
  without it, the script waits for that member's new process to report NORMAL
  before killing another. This makes the returned member necessary to commit
  and read the expected appends. It needs neither privileges nor Java.
- `tests/jepsen/` starts each server in a network namespace of its own
  (decisions/nodes-as-namespaces), and Jepsen drives ten `kv client` processes
  (decisions/c-client-under-jepsen). Elle generates the load, transactions of
  appends to lists and reads of them, and checks the history for strict
  serializability. Every run needs a minimum number of successes, servers that
  live until their intended signal, and logs without sanitizer reports. The
  final process of each node must exit zero at SIGTERM. Without faults,
  every transaction must succeed.
- Under faults, Jepsen cuts peer traffic at the receiving server (never client
  traffic), pauses servers, or kills and restarts a single process, in any
  combination. At the signal both peers must be live and never restarted
  or NORMAL since their last start. Refusal never waits for recovery:
  the nemesis may need to heal a cut first. Kills rotate but may repeat
  on a recovering member. The harness waits for exit and at least a second
  down, alternates kept and empty disks, and retries only a transient ring
  memory-lock refusal. Each launch keeps its exit status and log.
- Operations may fail or have unknown outcomes; Elle still checks the whole
  history. Kill histories also check that the other two members were eligible
  at each signal, that no log was set aside, and that each restarted process
  not killed again reported NORMAL before load ended. A kill-only run must
  kill every member and restart both with and without a log. The group
  answering is not evidence that the third member rejoined.
- After the timed phase drains, the final generator heals cuts, resumes
  servers and brings back any killed process, for the faults enabled. The checker
  requires each final repair's successful completion, not a timed repair or
  the invocation. Every transaction *invoked* at or after the latest final
  completion plus settling time must succeed, and a separate minimum count
  prevents an idle group from passing. Written histories and fixtures using
  the Jepsen interpreter with stand-in clients and node effects pin these
  checks independently of the live group. The [Jepsen guide](../../tests/jepsen/README.md)
  lists the history markers. Each kill report relates the signal, start
  and observed NORMAL (with committed count) on the history clock: time to
  recover by disk treatment, and gap in successes by role at the kill.
  Overlapping faults can contribute to the same gap.

### What each layer proves

| Layer | Proves | Does not prove |
| --- | --- | --- |
| Unit | Each module's own contract, edge values and failure paths, in isolation | That modules compose; that a double behaves like the real protocol or kernel |
| Core integration | The core's behaviour over scripted scenarios, with every operation it issues checked by the host's oracles | Behaviour on real storage, network or time; schedules no test scripted |
| API conformance | The documented contract of `include/vsr.h`, independent of any host | Behaviour of a replicated group |
| I/O integration | The borrowed-ring kit and the test driver on this kernel; the executor contract identically over the simulation and the ring | Kernels other than the runner's; the rows that skip (open/test-ring-conformance-skips); NAPI on a device (open/test-uring-napi-device) |
| I/O world | The engine, store, links, streams and snapshots composed with real cores, exactly once and on one history, over the simulation and over real rings; a replica starts from what a crash at any disk record of its life, or of a fetch, leaves, and from damage to each of its files or their loss | Schedules no test scripted; the client library against engines, which the seeded I/O scheduler runs |
| Seeded I/O scheduler | Safety of real engines, cores and stores under drawn configurations, requests, crashes and restarts within the failure budget, learners that join, members added, removed and replaced ([iocluster-members.md](iocluster-members.md)), and convergence and progress with one member down once faults cease; the client library against engines, across retries, redirects, membership changes and client crashes, with linearizable keys, and read barriers against the history; all for the seeds and profiles run ([iocluster.md](iocluster.md)) | Correctness beyond the seeds explored; real rings; witnesses, role changes and disjoint groups, which the core's scheduler draws |
| Regression | Each reproduced bug stays fixed, or stays reproduced while open | Anything beyond its scenario |
| Seeded scheduler | Safety under random schedules and faults, and convergence once faults cease, for the seeds and profiles run | Correctness beyond the seeds explored; real I/O; in `make check`, flag `2`, and flag `32` beyond two seeds (they run in campaigns); that a vote comes from the run that called, which `late_vote` pins |
| libFuzzer | The validator, the checked arithmetic, the decoders, recovery and the scheduler take arbitrary input without a crash, and agree with their oracles | Anything in `make check` or CI: `make fuzz` runs by hand |
| Benchmark | Nothing: it measures | Any performance bound (open/test-core-measurement) |
| Walkthroughs | The documented walkthroughs run as narrated | Coverage beyond them |
| Jepsen | The loopback script checks restarts with a retained or lost log. In a Jepsen run the checker accepts, the history of real `vsr-client.h` clients passes Elle's strict serializability check, the group answers after the tested faults, and the servers exit cleanly | Recovery after individual cuts during the timed phase; recovery of every replica in a run without kills; simultaneous restarts or disk faults other than single-replica log loss; snapshots, membership changes or read barriers; the schedules of another run, since none can be replayed; a real network between machines |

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
`tests/fuzzy/scenario.c` with its profile flags. The host oracles H1 to H11
run on every action of every scheduler run and of every test over
`tests/lib/memory_cluster`.

| Obligation | Coverage | Where |
| --- | --- | --- |
| Message loss, duplication, reordering | Covered | Scheduler, every profile (`drop`, `duplicate`, `deliver` actions) |
| Partitions | Covered | Scheduler flag `4`; `partition_heal` (simulated quorum commit on a surviving TCP carrier and on a replacement after expiry); `iocluster` profile 2180 (surviving TCP partitions with other network faults) |
| Concurrent view changes and recovery; recovery during view change | Covered | Scheduler flag `8` (crashes in VIEW_CHANGE, RECOVERING, TRANSITIONING, up to `f` down) and `128` (votes and calls that outlive their sender's state); `view_change_edges` (`recovering_primary`, `restart_while_recovering`, `skew_and_interrupt`); `transitions`; regressions `review_epoch_recovery_vote`, `epoch_announcement_recovery`, `late_vote` (votes and calls of runs that lost their state), `recovery_below_view` (a recovery below the view that the member stored), `recovery_before_boundary` (recovery of a log that ends in a RECONFIGURE, undecided or committed) |
| Restart without state of a replica that a RECONFIGURE admitted | Covered | Regression `admitted_recovery` (both policies, an outdated replicated store, a second restart, epochs in between, a crash after each effect of the handoff). With flags `32` and `128` the scheduler reaches it: without the debt, seed 3 of profile 160 fails S3 |
| Lost voter in an epoch with `f = 0` | Covered | `admitted_recovery` (both policies: primary learns the epoch from a backup missing its proposal; backup restarts from a partial prefix that crosses the boundary; a durable NORMAL record with debt also stays fenced) |
| Restart of a replica whose known members have all retired | Covered | Regression `restart_seed` (a learner, one that missed an epoch and is named by a group that tolerates it, a member that stayed and one left out, from NORMAL, VIEW_CHANGE and RECOVERING records); the scheduler restarts with the group it knows as the seed, and seed 27 of profile 160 fails S6 without the question to the seed |
| Restart without state of a learner that never voted | Covered | `admitted_recovery` (both policies: the learner catches up but still owes recovery, replaces a dead member, and cannot vote until a quorum answers in the admitting epoch); `view_change_edges` checks that unnamed senders get no RECOVERY reply; `iocluster` checks the proposal budget for an owing learner replacing a dead member |
| Restart without state of a member whose seed names it | Covered | Regression `seeded_recovery` (both policies, a second loss, `f = 0`); `iocluster` with membership changes and crashes reaches it |
| A witness that loses its state while only the primary holds the committed prefix | Covered | Regression `witness_recovery` (both policies; three members and five, a demoted member, a lost image); scheduler seed 6453 of profile 128, which fails S6 without the wait |
| Crash injection at transaction and checkpoint boundaries | Covered | `lifecycle` `append_crashes` (crash before the STORE executes, after it is readable but unacknowledged, after it is durable but unacknowledged) and `snapshot_crashes` (four stages around CAPTURE and SNAPSHOT_SYNC); scheduler crashes at any action, with the host discarding non-durable revisions and snapshots (`mem_store_crash`); on real stores, `integration/crash_points` (a crash at every record of a cluster of one, in each durability and sync mode, of a member's FETCH, and of its start over damaged files or strays, losing the writes and names no fsync covers) |
| Reordered effect completions | Covered | Scheduler separates `execute` from `complete` and picks effects at random; `normal_contract` `reversed_stores` |
| Deadlines that bring work, whatever is outstanding | Covered | H11 on every step, so in every scheduler profile; regression `held_store_deadline` (each kind of round with its STORE held, past `view_timeout_ns` too); `view_change_edges` (`held_load_deadline`, `silent_primary`); `offers` `retry_without_slot`; `clients` `batch_delay_without_slot`; `dead_backup_apply` (the boundary's wait); `waiting_status` (each waiting flag's onset) |
| Transfers longer than the view timeout | Covered | `transitions` (a catch-up and a backup's transfer held in their chunks, FETCH, INSTALL and replay keep the view; one whose source dies does not) |
| Stale read rounds and read probes | Covered | Scheduler flag `64` with oracles H4 and S4; `reads` (`quorum_and_application_fence`, `backup_causal_and_deadline`) |
| I/O faults | Covered | Scheduler flag `16`; `lifecycle` `failure_matrix` (every operation with every status); `failures`; `checkpoints` `capture_retry_and_stop`, `failed_snapshot_sync_fences` and the `lost_` tests (a SNAPSHOT_SYNC that ends RETRY) |
| Disjoint epoch handoff | Covered | `epochs` `disjoint`; `walkthroughs/epochs`; scheduler flag `32` (disjoint successor of warmed learners) |
| Witness promotion and demotion | Covered | `promoted_witness` (donors behind the witness's own log, with each kind of transfer); `epochs` `promotion` and `same_members` (the demoted member keeps its donor image and executes nothing as a witness); `checkpoints` `demoted_donor_drops_and_returns`; regression `demoted_before_installed` (a witness demoted or removed before its promotion is installed); scheduler flag `32` role swap |
| Demotion during disjoint handoff | Partially | Separate proposals only (open/test-demotion-in-disjoint-handoff) |
| Duplicate CHECK_EPOCH requests across redirects | Covered | Scheduler flag `32` (`CHECK_EPOCH` resubmitted with the same identity through redirects, oracle S5); `epochs` `same_members`; `clients` `routing` |
| Cache eviction | Covered | `client_cache_entries = 1` in `replication`, `normal_contract`, `epochs`, `clients`, `capture`, `checkpoints`, `failures`; scheduler varies client and log cache sizes; `offers` `eviction`; regressions `pressure_reload`, `lagging_reload`, `matching_retry_after_eviction` |
| Maximum-size commands and manifests under completion backpressure | Covered | `clients` `payload_backpressure` (maximum commands with APPLY held); `audit` `exact_apply_reservation`; `capture` `manifest_at_limits`; scheduler flag `2` |
| Maximum-size results | Partially | The planner reserves `batch_entries * result_bytes` (`api_contract`, `unit/layout`); no result fills `result_bytes` (open/test-maximum-size-results) |
| A store short of room for entries or clients | Covered | `room`; scheduler flag `256` (safety and S6 only: what each number counts is `room`'s to check) |
| A log that fills up, in normal work, at starts and in transfers | Covered | `full_log` (which checkpoint is taken when, whole groups on logs of twenty entries, and two short members whose uncommitted tails block each other until one moves, with crashes in the move and a witness; a stale entry replaced with room and without, with a crash before and after its TRUNCATE, and the tail below it that then moves, also after a crash in that move, but not for a start alone); scheduler flag `512` (no STORE past the bound, and S6: hints checkpoint there too, so it doesn't show that a full log asks by itself); over the real store, `log_room` (groups whose log or index fills by traffic, the smallest log, a growth held or refused, a backup whose stale entries fill the smallest log) and `full_disk` (restarts of a log close to full, of a member whose captures fail too, and 1200 snapshot fetches that are refused) |
| A kernel that refuses memory, files or network | Covered | `kernel_refusals` (every shortage and environment errno on the engine's link, listener and slot-clear records and on its submissions; links back within the dial bound); `unit/engine_tables`, `unit/engine` and `unit/link` for each rule alone |
| Disks that are full, fail or hang | Covered | `full_disk`, in both durability and both sync modes (growth refused, each kind of record failing on one member and on all, reads that hang, one in five failing, hangs of up to a minute, a disk with no free byte, a fault that begins under a capture or a SYNC, under a full index, a crash meanwhile, more clients than the table takes, reads that fail or hang on the primary while a backup lags, with requests and without, after which the other two serve in one view and the views stand, the smallest log while a member is away, a member cut off with an uncommitted tail for 2,000 view timeouts, which goes one view on at most, and the primary's reads hanging while all it loads is in its tail ring; a hang, a full disk and failed writes are held to standing aside: on a backup the group answers and no view changes, on the primary another leads, on all the views move by at most one from when fewer than a quorum can store, requests get BUSY and causal reads READ_READY); regression `stuck_disk` (in the core: a primary whose STOREs or LOADs hang is replaced, backups whose STOREs hang elect no one, BUSY while fewer than a quorum can store); `unit/store`, `unit/engine` and `unit/snapshot` for each operation alone |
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

`make check` runs only profiles 0, 93, 128, 160 and 861. The campaigns below
exercise flag `2`, and flag `32` and the others for more seeds and steps,
outside `make check` to bound its time. They run by hand, only when a person
asks for one, and no change needs one to land: [CODING.md](../../CODING.md)
"Before you finish" sets the limits. After a change to the core
(`src/*.c`), run the tests that cover it and the scheduler runs of
`make check` instead.

These are the campaigns to choose from, run from a build directory:

| Command (`./tests/fuzzy/cluster ...`) | Seeds |
| --- | --- |
| `1 1 600 quiet 127 200` | 200 |
| `1 1 2000 quiet 127 32` | 32 |
| `1 1 600 quiet 34 100` | 100 |
| `1 1 2000 quiet 2 32` | 32 |
| `1 1 600 quiet P 32` for `P` in 2, 3, 32, 127 | 32 each |
| `1 1 600 quiet P 1000` for `P` in 128, 130, 221 | 1000 each |
| `1000 1 600 quiet P 1000` for `P` in 2, 3, 6, 7 | 1000 each |
| `1 1 2000 quiet P 150` for `P` in 6, 7 | 150 each |
| `1 1 600 quiet P 200` for `P` in 256, 258, 349, 351 | 200 each |

A failing seed becomes a regression test. Until one fixes it, it is an open
record (`docs/design/README.md` "Open problems").

Flags `32` and `128` together are not in the table. Seeds 1 to 40 at profile 160 pass,
600 steps each, which says nothing of other seeds.

## Edges

- **Simulation** ([sim.md](sim.md)). The I/O world's `IOW_SIM` backend,
  the conformance suite's simulation column and the engine's unit test run
  on `vsr-sim.h`'s world. The world supplies the virtual clock, the
  network, disk and clock faults and the crash model; its own ownership
  checks (the bytes a record reads, and provided buffers, checksummed
  until they come back) abort the test. `pure_executor` and
  `faulty_executor` wrap its executor handle like any other.
- **I/O layer** (`docs/design/io/`). The engine primitives and their purity
  rule, which W5 enforces, are in [io/engine.md](io/engine.md); the executor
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
  client bookkeeping alone; no harness in `tests/lib/` drives it. The Jepsen
  layer's clients are processes built on it.
- **Examples** ([examples/README.md](../../examples/README.md)). The Jepsen
  layer drives the service by its CLI and reads transaction replies, server
  status reports, logs and exit statuses.
- **Walkthroughs.** The walkthroughs link the in-memory host and plug
  `tests/lib/kv_application.c` into it through `struct mem_application`.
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
  counts as a skip: for example, the ring-dependent integration tests
  when no ring can be made.
- libFuzzer writes a crashing input to `tests/fuzzy/artifacts/`; the
  target that produced it replays it.
- A Jepsen run that isn't valid exits with a status other than 0 and names the
  part of the check that refused it. Its directory under `tests/jepsen/store/`
  holds the history, Elle's account of each anomaly, and every server's and
  client's log; the job keeps it as an artifact. When a run throws, its servers
  are resumed before being stopped. The current plans are all strict: a checker
  refusal fails the job. A fault run can instead be marked with an open problem:
  a pass or verified checker refusal is reported against that record. A run that
  could not execute still fails the job.

## Known limits

- Tests over real rings do not replay: their faults come from a seed, the
  kernel's timing does not. Jepsen seeds its generator, but the live run
  records no seed that could replay its process and network timings.
- Two of three members can answer, so the client recovery check cannot
  establish that the third is reachable or running. The kill fault exercises
  only single-replica loss in `VSR_REPLICATED`, and polls process status to
  observe rejoining. The service has no snapshots, membership changes or read
  barriers. Library-only pull requests run the no-fault Jepsen test and
  loopback script, not the Jepsen fault plan.
- Some conformance rows skip on the ring (open/test-ring-conformance-skips),
  and NAPI is never polled on a device (open/test-uring-napi-device).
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
