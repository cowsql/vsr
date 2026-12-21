# Test layers

All tests, drivers, fixtures, corpora, and benchmarks belong under `tests/`.
Fuzzing and seeded fault simulation share one directory.

| Directory | Purpose |
| --- | --- |
| `unit/` | Small deterministic tests of one module each: the core's, the I/O layer's, the simulation's, the client's and the harnesses' own in `lib/`; some test the core's runtime against a protocol double instead of the real protocol |
| `integration/` | Public API and host adapter contracts: real cores in the in-memory host of `lib/`, the independent driver-facing API conformance suite (`api_contract`), a compile-only header check (`header.c`, built into `libheader.a`), the translation kit on real rings and the contract shared by the Linux test driver and simulation, and the I/O layer end to end over `lib/io_world`: engines, cores and stores on simulated nodes and on real rings. A program that needs a ring exits 77, a skip, when the kernel cannot make one |
| `fuzzy/` | Coverage-guided fuzzing with libFuzzer harnesses, built only with `--enable-fuzzing` and run by `make fuzz`, and the seeded cluster/fault simulation described below, which `make check` runs |
| `regression/` | Minimal reproducers of bugs, one per program; a reproducer of an open bug is listed in `XFAIL_TESTS` and expected to fail. Each header comment gives its origin; `regression/README.md` gives the conventions |
| `benchmark/` | Measurements of the core: arena bytes, step counts and `vsr_step` timings over a small configuration matrix, run by `make benchmark` outside `TESTS`; copying and cache behavior are not measured. `benchmark/README.md` describes the output |
| `jepsen/` | Three real servers in network namespaces and ten client workers: Elle checks strict serializability, and fault runs check quorum recovery after partitions and pauses. `lein test` exercises the checker, generators and control fixtures without live servers. The fault-free and fault CI jobs build the service and run `examples/kv-loopback` before Jepsen; `make check` runs none of it. See [jepsen/README.md](jepsen/README.md) |
| `walkthroughs/` | Narrated programs over the in-memory host of `lib/`, each a demonstration of one feature of the core and a test of it. [walkthroughs/README.md](walkthroughs/README.md) describes them |
| `lib/` | Shared test-only assertions (`check.h`) and harnesses: the in-memory store and cluster host (`memory`, `memory_cluster`) that check every step against the host oracles; the seeded PCG generator (`random`); the per-key linearizability checker (`linearize`); the executor wrappers (`faulty_executor`, `pure_executor`); and `io_world`, engines over the simulation or real rings with a digest application checked against one history per cluster, and a pluggable one such as `kv_application`, a small key-value store, on top. [docs/design/harnesses.md](../docs/design/harnesses.md) describes their oracles |

`make check` builds the header-check archive and runs every program in
`TESTS` (the unit, integration, regression, fuzzy and walkthrough layers'
programs) using Automake's parallel test harness.
Failures appear in `test-suite.log` and per-test `.log` files in the build
tree. `make check-unit`, `make check-integration`, `make check-regression`,
`make check-fuzzy`, and `make check-walkthroughs` run one layer each, and
`make check TESTS='PROGRAM ...'` runs the programs named. The programs in `XFAIL_TESTS` reproduce open bugs and are
expected to fail; one that passes fails the run as `XPASS`. `Makefile.am` lists
each layer's programs; a test file's header comment says what it checks and
where it came from. Some programs read switches from the environment: the
integration programs over `lib/io_world` run one test with `IOW_TEST=NAME`, take another
world seed with `IOW_SEED=N` and print the world's trace with `IOW_TRACE=1`;
`tests/integration/full_disk` also takes `IOW_VIEWS=N`, as its header says;
`tests/integration/crash_points` repeats one crash when it is given the
arguments that its failure prints; the store's are described below, and the
header comments of `tests/unit/engine.c` and
`tests/integration/executor_conformance.c` name theirs.

ASan and UBSan are on by default, including in the library under test. Keep the
shared `AM_CFLAGS` and `AM_LDFLAGS` when adding a target so every executable
layer retains instrumentation. Any sanitizer violation must fail the test.

Register a new test program explicitly in the top-level `Makefile.am`: add it
to its layer's list (`UNIT_TESTS`, `INTEGRATION_TESTS`, `REGRESSION_TESTS`,
`FUZZY_TESTS` or `WALKTHROUGH_TESTS`), which `check_PROGRAMS` and `TESTS`
include, and give it `_SOURCES` and `_LDADD`. Add private sources to `src_libvsr_a_SOURCES`; link
tests against `src/libvsr.a`. Do not include the library's `.c` files in tests.

Use `lib/check.h` instead of `assert()` for test expectations so release builds
still test behavior. Tests must work from a separate build directory and not
write into the source tree. Register fixtures with `EXTRA_DIST`, resolve input
fixtures relative to the source tree, and keep generated data in the build tree.
Every randomized failure must print its seed and produce a replayable trace.

See [development workflows](../docs/development.md) for tools and commands.

`make fuzz` uses libFuzzer with ASan/UBSan and defaults to 10,000 executions
per harness. Use `FUZZ_RUNS=-1 FUZZ_ARGS='-max_total_time=60'` for a time
budget instead (`-runs=0` only replays the corpus). Corpora and
crashes live in the build tree under `tests/fuzzy/corpus/` and
`tests/fuzzy/artifacts/`, and survive `make clean`. Replay with the harness that
produced the artifact, e.g. `./tests/fuzzy/validation PATH_TO_ARTIFACT`; keep
useful minimized inputs in source control and list them in `EXTRA_DIST`.
The `frame` and `entry` corpora are seeded by `tests/unit/codec`, which writes
encodings it builds when `VSR_CODEC_CORPUS` and `VSR_CODEC_ENTRY_CORPUS` name
directories.

`tests/fuzzy/recovery` drives the random walk of `tests/unit/store` from its
input: STOREs, SYNCs, RECLAIMs, LOADs, captures, writes, flushes and growths
that fail, and crashes with torn writes, lost unflushed blocks and flipped
bytes, each recovery compared with an independent reading of the raw image and
with a model of the log. The unit
test runs twelve seeded walks; `./tests/unit/store SEED [BYTES]` runs the walk
of one seed instead of the tests (its input is SEED's splitmix64 stream, so
seeds replay under every compiler), `VSR_WALK_TRACE=1` prints every step, I/O
and the image at each crash, `VSR_STORE_TEST=NAME` runs one test, and
`VSR_RECOVERY_CORPUS=DIR` writes the default walks' inputs there (`make fuzz`
seeds `corpus/recovery` so). Replay a recovery artifact with
`./tests/fuzzy/recovery PATH_TO_ARTIFACT`.

## Seeded cluster scheduler

The scenario engine lives in `fuzzy/scenario.c`. Every nondeterministic decision
is one bounded choice taken from a pluggable source: `fuzzy/cluster` draws them
from the seeded PCG generator, `fuzzy/cluster_fuzz` from a libFuzzer byte stream.
The scheduler accepts `SEED COUNT STEPS [trace|quiet] [PROFILE] [SEEDS]`
and runs the `COUNT` seeds from `SEED` on (defaults: seed 1, 32 seeds, 600
steps, header without trace, profile 0); `trace` adds the action trace, and
any other fourth word, such as `quiet`, keeps the header alone. For example,
from a build directory:

```sh
./tests/fuzzy/cluster 1 1000 2000
./tests/fuzzy/cluster 9 1 600 trace > seed9.log 2>&1
./tests/fuzzy/cluster 1 1000 2000 quiet 7
./tests/fuzzy/cluster 1 1 600 quiet 127 200
```

Each run prints its seed and configuration before executing. The optional trace
prints the exact actions with stable node indices, queue indices, effect IDs,
and logical times; replay uses no process addresses or wall-clock inputs.
The scheduler separates effect execution from completion, reorders messages,
drops and duplicates traffic, changes logical time, crashes and restarts a
member, issues checkpoint hints and read barriers, retries segmented commands,
and varies work/output/effect/cache limits. The independent host checks safety
after each action; the scheduler additionally checks that two NORMAL members in
the same epoch and view never report different primaries, that a member's
committed position never decreases within an incarnation or across a restart
(against its durable hard state, or in replicated mode and after the loss of
its disk against the highest position that `f + 1` other recovered members
reported committed at the crash), and that
every `READ_READY` fence satisfies its barrier (`applied >= min_op`; for a
linearizable read also `applied >=` the commitment observed at admission) and
was granted by the primary of the fence's epoch and view. Once faults stop,
fair scheduling must commit a new request and catch up all full members. A
restart counts as unavailable until recovery finishes; another crash cannot
silently destroy the quorum required by the replicated durability policy, and
a proposed membership always tolerates the members of it already unavailable,
since a lost-state member rejoins the new epoch only through its quorum
recovery, and a learner that is behind may never hear of it.
Additional out-of-quorum safety scenarios belong in targeted tests without an
impossible liveness requirement.

A `SEND` that an action executes or completes gets `RETRY` whenever its
destination is down, as from a real host that cannot reach the peer, and once in
32 otherwise. The fair runs of the host (`mem_cluster_run`), which warm up and
heal the cluster, complete every `SEND` `OK`.

Profile flags combine by addition: `1` begins with 16 committed commands and
optional checkpoints; `2` uses the exact minimum lease and payload budgets with
maximum-size commands; `4` adds changing network partitions. Profile `7` enables
all three. Profile `0` starts cold. Each flag consumes choices only when it is
set, so a seed's schedule under a profile does not depend on the flags that
profile leaves out. The seed header records the profile as part of the
scenario.

| Flag | Behavior |
| --- | --- |
| `8` | Harsh crashes: a member may crash in any state (view change, recovering, transitioning, installing) and several may be down at once, within the failure budget below. |
| `16` | I/O faults: transient `RETRY` on `LOAD` and `SNAPSHOT_SYNC`, and `RETRY`/`NOT_FOUND` on `SNAPSHOT_CAPTURE`, `SNAPSHOT_FETCH`, `SNAPSHOT_DROP`, and `RECLAIM`, at most one in eight of the chosen effects and at most `STEPS/4` in total, never on the fencing operations (`STORE`, `SYNC`, `APPLY`, `SNAPSHOT_INSTALL`) and never once faults have ceased. |
| `32` | Membership: nonvoting learners join (full or witness) with the latest known membership as their seed; random `RECONFIGURE` requests admit a warmed learner, remove a member, swap full and witness roles, change `f`, bump the epoch, or hand off to a fully disjoint group of learners, always keeping `n >= 2f + 1` with at least `f + 1` full members, and naming a learner that isn't in the current epoch only within the failure budget below (the trace then has a `late_learner` line, with its index and its epoch); `CHECK_EPOCH` requests target `0..current epoch` and are resubmitted with the same identity through redirects; a pending `RECONFIGURE` is retried with the same identity and body until it resolves. |
| `64` | Reads under change: linearizable and causal read barriers issued right before crashes, partitions, and time advances (linearizable ones at the node that believes it is primary), checked as described above. |
| `128` | Late votes: a member's START_VIEW_CHANGE and DO_VIEW_CHANGE messages outlive its crash. They are neither delivered, dropped nor duplicated until it is `NORMAL` again or faults cease, and then are messages like any other. Under `VSR_DURABLE` a crash may lose the disk. One event in three takes a step towards the loss that confirmed votes prevent (`docs/protocol.md` "Messages from before a crash"): a member times out alone, one that has just voted crashes, a member restarts, or members get a few rounds of fair progress. |
| `256` | Room: some replicas' stores run short. One event in twelve tells a replica that its store takes zero to three more entries, or as many new clients, whatever it was told before. When faults cease, every replica is told of ample room. |
| `512` | Small logs: some of the first members have a log of 64 records for the whole run, and their hosts report what is free in it (`mem_node_bound_log`), so flag `256` tells these only of clients. A STORE past the bound fails. |

Profile `1023` enables everything. Four more programs are the same one with
other defaults and run under `make check` next to the profile `0` run:

- `tests/fuzzy/cluster_extended` runs as `./tests/fuzzy/cluster 1 16 600 quiet
  93` does: flags `1`, `4`, `8`, `16` and `64`. The campaigns described in
  `docs/design/testing.md` exercise flags `2` and `32` with other ones, to
  bound `make check` time.
- `tests/fuzzy/cluster_late_votes` runs as `./tests/fuzzy/cluster 1 16 600
  quiet 128` does. If the primary of a view counts votes of earlier rounds
  (the nonce comparison in `receive_do_view_change` taken out), seeds 4 and
  14, under `VSR_DURABLE`, and 10, 11 and 13, under `VSR_REPLICATED`, fail.
- `tests/fuzzy/cluster_late_membership` runs as `./tests/fuzzy/cluster 3 2
  600 quiet 160` does: flags `32` and `128`. If a replica that starts with RECOVER
  and without a store doesn't owe a quorum recovery
  (`vsr_transition_boot_missing`), seed 3, under `VSR_DURABLE`, fails S3.
  `tests/regression/admitted_recovery` scripts such a failure. A change that
  moves the schedules may bring an open problem into the range; then pick another
  one that passes and still has a seed that fails so.
- `tests/fuzzy/cluster_room` runs as `./tests/fuzzy/cluster 1 16 600 quiet 861`
  does: the flags of `cluster_extended`, `256` and `512`.

Failure budget. At most `f` members of every configuration that may still need
them can be unavailable at once, where unavailable means crashed or restarted
without finishing recovery (still `STARTING` or `RECOVERING`, or `WARMING`
unless it is a learner that retained debt-free durable state). `TRANSITIONING`
also counts in replicated mode or with flag `128` while it owes a quorum
recovery: the replica has learned a later epoch and restored nothing yet.
With flag `32`, a learner that a proposal names while it isn't in the epoch
that the proposal ends is unavailable too, until it reaches that epoch or a
later one (`docs/design/decisions/late-learner-counts-as-unavailable.md`). It
may crash meanwhile, as it is counted already: a replica counts once, whatever
the reasons. A replica that restarted without its state, or under flag `128`
without its disk, stays unavailable until it is `NORMAL` in a group with
`f > 0`. Catching up as a learner doesn't clear what it owes. The configurations
are the latest known membership, a pending proposal, and the current and
(until `STEADY`) previous membership of every
live node; the budget is the smallest `f` among them. Successive restarts do
not reset the budget: only a finished recovery does. A removed member that lost
its state, in replicated mode or with its disk, has no group left to recover
from, so it is treated as stopped and never restarted. Every restart gets the latest
known membership as its seed (`mem_node_seed`), as docs/vsr-api.md "Initialization" asks
of a host. One crash is outside
this budget: with flag `32` but neither `8` nor `128`, the one member that
crashes at a time may belong to a group with `f = 0`.
With flag `32`, liveness after faults cease is judged against the current
membership: every current member must be `NORMAL` and `STEADY` in that epoch
with the new request committed and, for full members, applied; removed members
must be `RETIRED` or stopped, except that one which no configuration of its
current run ever named, nor its store, can't know of its removal and counts as a
learner; every learner must be `WARMING` and `STEADY` in the current epoch with the new
request committed. A replica in an earlier epoch whose known members, those of its
configuration and of its seed, have all retired or stopped can't find the group by
itself. Once faults have ceased, the scheduler stops such a replica in good order and
starts it again, once for each replica (`cut_off` in `fuzzy/scenario.c`).

Campaign mode. A trailing `SEEDS` argument (`quiet` required) runs seeds
`SEED..SEED+SEEDS-1` in one process, ignores `COUNT`, prints only the header
and replay command of each failing seed, and ends with a pass/fail summary. A
failing check aborts only that seed; its cluster is abandoned and the process
exits nonzero without the leak checker. Without `SEEDS`, each run prints its
header and a failing check ends the process.

`tests/fuzzy/cluster_fuzz` (a `--enable-fuzzing` build, run by `make fuzz` with
`-max_len=512`) drives the same engine from libFuzzer input: the first byte is
the seed label, the second the profile (masked to `127`, so that an artifact
from before flag `128` replays the same schedule, so `256` and `512` are out of reach), the run takes one step per
three further bytes, and every later byte (two bytes for a choice
among more than 256) selects the next action or parameter; an exhausted input
keeps choosing zero.
Replay an artifact with `./tests/fuzzy/cluster_fuzz PATH_TO_ARTIFACT`, with
`VSR_CLUSTER_TRACE=1` in the environment for the action trace.
An open failure found by the seeded scheduler that no regression test fixes yet
gets an open record under `docs/design/open/` with its mechanism and one replay
command (`docs/design/README.md` "Open problems").

## Seeded I/O scheduler

`tests/fuzzy/iocluster` draws a group of three to five real engines, cores
and stores of `tests/lib/io_world` on one simulated world, its configuration
and a sequence of actions from a seed, checks I1 to I5 after every action and
demands convergence and progress with one member down once the faults stop.
Under flag `256` it also runs client programs built on `include/vsr-client.h`,
checks what they observe (I8 and I9), and at the end that every key is
linearizable (I10). Under flag `32` the group changes its membership: learners
join and are admitted, members are removed, and one that dies is replaced
(`docs/design/iocluster-members.md`); every membership a replica or a reply shows
is the one proposed for its epoch (I11). `docs/design/iocluster.md` holds its
flags, budget and oracles. It takes the
core scheduler's arguments, `SEED COUNT STEPS [trace|quiet] [PROFILE] [SEEDS]`,
with `COUNT` 1, `STEPS` 200 and `PROFILE` 0 by default; a profile with a flag
it doesn't take is refused with exit status 2. From a build directory:

```sh
./tests/fuzzy/iocluster
./tests/fuzzy/iocluster 3 1 200 trace 2180 > seed3.log
./tests/fuzzy/iocluster 1 1 200 quiet 1 100
```

Without arguments it runs what `make check` runs: seeds 3, 11 and 12 under
profiles 2, 260 (partitions and client programs), 1983 (warm start, extreme sizes,
partitions, harsh crashes, disks, membership changes, network faults, client
programs, damage and kernel shortages), and 36 (partitions and membership
changes), then seed 3 under profile 2180 (partitions, network faults and TCP
partition retransmission), 200 actions each. Flag `2048` modifies the partitions
of flag `4`: a surviving TCP connection resumes at its next unblocked retry,
not at the heal. Without `2048`, partitions keep the default stall/reset mode.

Flag 2 draws the block size, the slab size and commands up to the largest one
slab carries, and in one seed in four the smallest log, write-behind and limits
that attach; its header line `extremes:` names them. One seed's trace is the
same, byte for byte, at every run.

Flag `256`'s action trace names programs and lanes by their indices, each
request with its command, each attempt with the member it goes to, and each read
with its barrier's `min_op`. The run's last line counts what the programs did.
With flag `32` too, the trace names each `NEW_EPOCH` that moves a lane on and each
program that is told the membership, and the last line counts the `NEW_EPOCH`
replies that lanes, queries and reads took and the calls of `vsr_client_learn`.

Flag `32`'s action trace names each replica that joins and the node it is on,
each proposal with its members, each send of it, when its epoch is known to be
committed and when its handoff is done. The run's last line counts the learners
started, the members added, removed, replaced and dead and the nodes cleared, and
gives the last epoch and group. A member that enters `NORMAL` while a later epoch
waits for its fence, put back in `vsr_protocol_normal` of `src/protocol.c`, is
found by no seed tried, 200 actions each: seeds 1 to 10 of profiles 36, 52 and 308
and 1 to 170 of profile 188, in none of which a member reached `NORMAL` with a
descriptor waiting, nor seeds 11 and 12 of profile 36 and 1 to 6 of profiles 32
and 44.
`tests/regression/fence_before_normal` scripts it.

Flag `512`'s action trace names each damage it draws, each start that found
damage and came back `NORMAL`, and each replica that failed with `CORRUPT`;
its line `damage: drawn ...` at the end phase counts them for the run.
Without `ioc_mark_damage` on bit rot, seed 1 of profile 645 fails I4 once
the rot is at 1000000 ppm for eight view timeouts.

The primary that applies nothing until every member was sent the commitment
(`docs/design/decisions/boundary-final-commit.md`), put back in
`boundary_waits` as a wait for every member at every commit, fails no seed
from 1 to 200 of profile 0, 200 actions, nor with I7 asking eight times as
many requests: in the simulation a SEND to a crashed member ends with RETRY,
and the COMMIT the primary sends next lets it go on.
`tests/regression/dead_backup_apply`, whose SENDs to the dead member never
end, catches it.

A log made without the directory's flush before `READY`
(`docs/design/decisions/log-created-aside.md`), put back in `src/io/store.c`
as a `FILE_RENAME` completion that calls `creation_done` at once, fails seed
1 of profile 8, 200 actions, on I3: member 1 crashes after its first SYNC and
before the first checkpoint, the crash loses the log's name, and its next
recovery finds no log. Under profile 9 no seed from 1 to 200 fails I3 (60
of them stopped first on I4, at a store batch larger than a record, which
the core no longer builds): the warm start's checkpoint flushes every
store's directory before the first crash, and no log is made again.

A failed flush whose bytes are not written again
(`docs/design/decisions/failed-flush-writes-again.md`), put back in
`rewind_try` of `src/io/store.c` by leaving `issued` where it was, fails
seed 1 of profile 17, 200 actions, the first seed tried: I3, a member whose
flushes failed under flag 16 and that was crashed once the fault ended
recovers transaction 0 of at least 273, its log found damaged.

A shortage on an `ACCEPT` that stops the engine
(`docs/design/decisions/errno-classes.md`), put back in `src/io/link.c`'s
`listener_complete` as a failure set by an `ACCEPT` that fails with any
errno but `ECANCELED` and `ECONNABORTED`, fails seed 1 of profile 1025, 200
actions, by I5: an engine stopped with `-ENOBUFS`.

A route compared with an older entry of its client, put back in `decide_route`
of `src/protocol.c` as a `known` set by every entry the merge takes, whatever
its request number, is found by no seed from 1 to 200 of profile 268, 200
actions (I8 would name the `INVALID`).
`tests/regression/matching_retry_after_eviction`, which scripts the schedule,
catches it.
