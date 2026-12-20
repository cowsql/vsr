# Jepsen on every pull request, and a fault test of partitions and pauses

## What it is for

The Jepsen job of `.github/workflows/jepsen.yml` takes a minute or two and
proves vsr end to end, through `examples/kv`, on real processes. It becomes a
check of every pull request, as it is. Beside it comes the first fault test:
network partitions between the servers and paused servers, with the group
required to answer again once the faults end. That one runs on the rules the
Jepsen job has today: every night, by hand, and on pull requests that change
the service, the Jepsen test or its workflows.

## Settled

- The job as it is now, three runs of 30 s with no faults, runs on every pull
  request, except one that changes only Markdown files or files under `docs/`,
  the same rule as in `ci.yml`. It also keeps its nightly run and its manual
  start.
- The fault test runs every night, by hand, and on pull requests that change
  `examples/`, `tests/jepsen/` or a Jepsen workflow.
- Faults are partitions and pauses only. The service is unchanged: still
  `VSR_REPLICATED`, three full members, each started once on an empty
  directory.
- A defect that the faults find in the library isn't fixed here: the goal
  records it as an open problem, lands the test with the run that finds it
  marked, and reports it in its result ("If a run finds a defect").
- Built as one goal.

## What doesn't change

- `examples/` and the service: no source file of `examples/` changes. Nothing
  under `src/` or `include/` changes either.
- `make`, `make check` and `ci.yml` still don't build `examples/kv`.
- A run without faults is what it is now: the same load, the same three parts
  of the check, with no `:fail` or `:info` allowed.
- `tests/jepsen/cluster`: its interface and its statuses.

## Parts

### 1. Every pull request runs the run without faults

In the workflow that runs the runs without faults, `pull_request` takes
`paths-ignore: ['**.md', 'docs/**']` in place of `paths:`. `schedule` and
`workflow_dispatch` stay. `main` has no protection rule, so the job reports and
blocks nothing; whether it becomes required is the owner's setting. If it
does, a workflow that a path filter skipped leaves its check waiting, and the
skip has to move into the job, as in `ci.yml`. The documents say so in one
sentence.

### 2. The faults in the Jepsen test

A new option, `--nemesis FAULTS`, takes a comma-separated list of `partition`
and `pause`. Without it, nothing changes. With it, the test uses Jepsen's
`jepsen.nemesis.combined` package: a fault starts or ends every
`--nemesis-interval` seconds, 10 by default, while the load goes on.

- **Partitions** cut traffic between servers and leave clients alone: the
  clients connect from the outer namespace, 10.77.0.254, and are never cut.
  The targets are `:one` (one node apart from the other two) and
  `:majorities-ring`. The README says what each target cuts with three nodes,
  as observed, not as assumed.
- A partition is made on the node that receives the traffic: a rule in the
  node's own network namespace drops packets from the cut nodes' addresses.
  Jepsen's `jepsen.net/iptables` finds a node's address by its name, which
  only `vsr.kv.nodes` knows here. So the test brings its own `jepsen.net/Net`,
  with `drop!` (or `drop-all!`) and `heal!` built on `vsr.kv.nodes/addresses`.
  The builder chooses `iptables` or `nft`, whichever works both as root on the
  runner and in a user namespace. The workflow installs its package, and the
  README lists it with the other requirements. Shaping (`slow!`, `flaky!`) is
  out of scope: the builder may leave it unimplemented, and the code must say
  so.
- **Pauses** are SIGSTOP and SIGCONT to a node's server, the PID in
  `server.pid`. `vsr.kv.db/Servers` implements `jepsen.db/Pause`. The targets
  are `:one` and `:all`. `stop!` sends SIGCONT before SIGTERM, so that a run
  that fails during a pause still ends its servers with status 0, not through
  the 30 s SIGKILL fallback.
- **The end of the faults.** When the time limit for the load is over, the
  nemesis heals every partition and resumes every server, with Jepsen's final
  generator. The load then goes on for `--settle` seconds (default 15) and for
  `--recovery` seconds after that (default 10). The time limit covers only
  the fault phase.

Load size: at 200 transactions a second, a 60 s fault phase plus 25 s comes to
about 17,000 transactions, far under the roughly 64,500 that fill a log. A
`kv client` that gives up is replaced, and each new one counts against the
group's 4096 clients. At ten workers and 5 s for each `info timeout`, a run
starts at most a few hundred clients, which leaves room. The README states
both bounds for faults, as it already does for the log.

### 3. The check with faults

`:elle` and `:servers` stay as they are. With `--nemesis`:

- `:outcomes` allows `:fail` and `:info`, and still needs `--min-ok` `:ok`
  transactions over the whole run.
- A new part, `:recovery`, needs every client operation invoked at least
  `--settle` seconds after the last fault ended to be `:ok`, and at least
  `--min-recovery-ok` of them (default 500). "The last fault ended" means the
  completion of the final generator's heal and resume in the history. Without
  `--nemesis`, `:recovery` isn't in the check.

`lein test` gets written histories for the new part: one valid run with
faults; one where an operation after the settle time is `:info`; one with too
few operations after it; and one run without faults, which still refuses any
`:fail` or `:info`. A test also checks that `stop!` resumes a paused server
before ending it, either through a written run or with a real `sleep` process
stopped and continued.

### 4. The workflows

The steps of today's job move into a reusable workflow,
`.github/workflows/jepsen-job.yml` (`on: workflow_call`). Its inputs are:
- the runs: one `--nemesis` value per run, with `none` for none, each one
  optionally marked with the name of an open record ("If a run finds a
  defect");
- the time limit;
- the artifact's name.

It keeps the `cluster` checks, the build with ASan and UBSan, `kv-loopback`,
`lein test`, the runs and the artifact. Two workflows call it:

| Workflow | Runs on | Runs |
| --- | --- | --- |
| `jepsen.yml` | every pull request but docs-only ones, nightly, by hand | `none` three times, 30 s each, as now |
| `jepsen-faults.yml` | nightly, by hand, and pull requests that change `examples/**`, `tests/jepsen/**` or `.github/workflows/jepsen*.yml` | `partition`, `pause`, `partition,pause`, 60 s of faults each |

Each run with faults uses the default interval, settle time and recovery time.
Each workflow keeps its own 20-minute bound. The two artifacts are
`jepsen-store` and `jepsen-faults-store`.

### 5. The documents

Each of these becomes false and is fixed in the same goal. Run
`tools/docs which` on every file touched for others.

- `docs/design/decisions/examples-outside-make-check.md`: what runs the
  example, and when. Its "price" paragraph changes: a pull request that breaks
  the example now sees it in its own Jepsen job, unless it changes only
  documents. The decision itself stays: `make`, `make check` and `ci.yml`
  still don't build `examples/`.
- `docs/development.md`, the "Continuous integration" section: three workflows,
  which runs when, and what each run does. Also the paragraph after
  `make examples/kv`, which says a library change "can break it unseen".
- `examples/README.md`, its second paragraph.
- `tests/jepsen/README.md`: the faults, the new options, the `:recovery` part,
  the new requirement, the bounds of part 2 and "In CI". Its first paragraph
  says "It injects no faults".
- The docstrings of `vsr.kv` and `vsr.kv.checker`, which say there are no
  faults.

## How to check the whole

- The goal's own pull request runs both workflows: it changes
  `tests/jepsen/` and the workflows. Both must pass. Report the counts of
  `:ok`, `:fail` and `:info` for each run with faults, and how long each
  workflow took.
- In the `jepsen-faults.yml` job of that pull request, or by hand in the
  goal's report, show that each fault really happened. For a partition, the
  servers' logs show a view change, or the history shows `:info`/`:fail`
  during the partition. For a pause, the history shows a stall. A fault that
  changes nothing proves nothing.
- By hand, not kept: a heal that leaves all three nodes cut off from each other
  fails `:recovery`, and so does a resume that leaves two servers stopped. One
  node left cut off or stopped would pass, since two servers are a group. The
  README says so.
- A pull request that changes only a Markdown file doesn't start `jepsen.yml`.
  Shown by the goal's report on how the filter reads, or by a docs-only pull
  request opened for the purpose and closed.
- `tools/docs check` and `make shellcheck` pass.

## If a run finds a defect

The test exists to find defects, and the first runs with faults may find one
in the library rather than in the test's own wiring. A defect in the wiring
(the nemesis, the net, the checker, the workflow) is the goal's to fix. For a
defect in the library, the goal works as follows:

- **It doesn't fix it.** Nothing under `src/` or `include/` changes. A fix is
  a change of its own later, with a regression test under `tests/`.
- **It records it.** It writes an open problem under `docs/design/`, in the
  form DESIGN.md gives for open problems. The record says what the run shows:
  the anomaly Elle names or the part of the check that refuses, the operations
  and server log lines that show it, which faults were active, and how often it
  happened over the runs tried. It also says what the goal could and couldn't
  find of the cause. It names the run in `jepsen-faults.yml` that finds it.
- **It lands the test anyway.** The reusable job's list of runs can mark a run
  as known to find a defect, naming the open record. Jepsen runs can't be
  repeated, and a defect may show in some runs and not others. So a marked run
  that the check refuses (status 1 or 2) doesn't fail the job, and neither
  does a marked run that passes. Both outcomes are written to the job's
  summary, with the record's name. A marked run that fails as a run (status
  255, a server that doesn't start, a `cluster` error) still fails the job,
  and so does any unmarked run. Only the runs that find the defect are marked;
  the others stay strict. `jepsen.yml`, the runs without faults, is never
  marked.
- **It reports.** Its result lists each defect found, its open record, the
  marked runs, and the artifact of a run that shows it. It asks nothing about
  it along the way.

If a defect stops every run with faults from telling anything else, for
instance a server that crashes at the first partition, the goal still lands
the marked runs and says so plainly in its result.

## Later goals, not part of this one

1. Kills and restarts: the service learns to rejoin. Under `VSR_REPLICATED`, at
   most `f` members may owe recovery at once.
2. `VSR_DURABLE`, then disk faults.
3. Read barriers, snapshots, membership changes.

## Open questions

None.
