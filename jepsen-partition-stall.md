# Make the group recover after every healed partition

Written against `main` at 3e8ef5ccabbc3520e721466dff2b38894f9de2f7.

## What it is for

The partition run of `.github/workflows/jepsen-faults.yml` found that the
group of `examples/kv` can stop committing for good, as far as the run sees,
after its network heals. `docs/design/open/jepsen-partition-recovery.md`
records it. This goal finds the cause, fixes it with a regression test, and
makes the partition run strict again. It also adds the partition that the
test doesn't make yet: one server reaches both others, which can't reach each
other.

## What is known

Facts, from the record, the run and the code on `main`:

- In the recorded run all three servers ended in view 28 at commit 5623,
  changing views without a commit. All 20 transactions invoked more than 15 s
  after the final heal timed out. Elle found nothing and no server crashed.
- It isn't every run: two of the three hosted partition-only runs that the
  record lists, and once locally. The partition run of pull request #351
  passed.
- A member raises its view by a timeout only once a quorum called for it
  (decisions/view-called-by-quorum). So a view that keeps rising means that
  calls do get through between some servers.
- All traffic between two servers, both ways, goes over one TCP connection,
  the carrier (decisions/carrier-link-rule).
- **Nothing in the engine gives up on an established link that delivers
  nothing.** The dial and handshake timeouts cover pending links only.
  `idle_timeout_ns` never closes a carrier with queued sends, counts a send as
  activity once the kernel has buffered it, and is 0 (off) in
  `examples/kv-server.c`. The only socket option the engine sets is
  `TCP_NODELAY`.
- `docs/design/io/link.md` bounds the time to a new link after a fault. No
  document bounds the time until an established link works again.
- The simulation doesn't show this. A connection that a partition crosses
  stalls and is then reset (`stall_reset_ns` in `include/vsr-sim.h`), so the
  engine always gets an error and redials. A Linux connection survives the
  partition and resumes late.

## Current decision: investigation only

The hosted comparison rules out silent TCP as the explanation for the full
observed stall. Drop it. The TCP hypothesis and its conditional remedies
below are historical, not instructions to implement them. Defer the simulator
mode. The comparison trace records message decode and queue admission, not
accepted vote quorums, history selection, or the start and end of catch-up.
Use passive phase observations to distinguish these before proposing a fix.
The one-second view cadence is not a phase-duration measurement. No timer,
protocol, wire, API or behaviour change, and no landing in this step.
Both historical batches' first trial receipts remain unknown.

### Aggregate receipts for the next measurement

Use the unchanged random comparison plan. From the successful final heal to
the end of common observation, count views whose designated primary reaches
an accepted vote quorum, selects a history, completes installation, or queues
NEW. Count a milestone once, not once per vote, member, poll, recipient or
retry. A milestone reached before the heal does not become a fresh one at
the heal. These are four marginal totals, not a reconstruction of a view.

Measure time actually blocked by each declared reason, clipping waits to the
observation window. State whose time is summed, the units, whether reasons
overlap, and counts of waits still open at view exit or observation end.
An outstanding lease or an active STORE, LOAD or transfer is not by itself
a blocked phase. Report unsupported reasons, missing coverage and ambiguous
boundaries as unknown or bounded, not zero. Add only aggregate observations:
no new per-view records, timestamps of individual milestones, heal-state
dumps, message sequences or replay fixtures.

Keep one compact receipt for every planned trial, including marked failures,
missing measurements and trial 1. Persist the receipts and print the entire
batch's compact index at job end so earlier trials survive log truncation.
Keep the existing trial identity, verdict, target summaries and commit
comparison. This is diagnostic work only; it neither changes the verdict
nor counts toward a post-fix streak. Report the first observed full-window
stall alongside the other trials. Do not select or target a fault schedule.
No fix is in scope; do not assume there is a regression test.

## Original suspect (ruled out for the observed stall)

While packets are dropped, Linux doubles the wait before each retransmission,
up to 120 s by default. After the heal, a connection stays silent until its
next retransmission, and each direction has its own timer. A long cut, or
several cuts in a row, can leave one direction silent for tens of seconds
while the other works. Then some servers hear each other's calls for a view
and others don't hear the new primary, so views rise and nothing commits. This
fits every fact above, but nobody has measured it.

## What to do, in this order

### 1. Prove the cause

- Sample ordinary random hosted partition-only runs with unchanged engine
  behaviour. There is no fixed Linux fault schedule. Add the random bridge
  before the baseline so both cohorts draw from the same targets with the
  same chances. Preserve the plan, workload, clocks and checker across sets.
- During each run, sample every peer connection in each node's namespace, for
  instance with `ss -tino`: retransmission timer, backoff, unacknowledged
  bytes and time since the last receive. Record which view messages each
  server sends and receives, with times. Tracing in the engine or the service
  for this is temporary.
- The suspect is confirmed if the stall lasts as long as a silent direction
  does, and ends when it delivers, with view traffic and quorum progress
  explaining the connection. Look for counterexamples in recovered runs.
  Observe only; do not interrupt connections to test the hypothesis. If no
  sampled baseline stalls or evidence is inconclusive, report and ask before
  selecting a fix. If a different cause is established, follow the evidence.

### 2. Fix it

If the suspect is right, bound how long an established peer link can stay
silent after the network works again. Two candidates, both kernel options on
the socket, set through a record as `TCP_NODELAY` is:

- **`TCP_USER_TIMEOUT`**: the kernel fails a connection whose data stays
  unacknowledged for that long. The engine then closes the link and redials,
  which is the path that the simulation and the tests already cover.
- **`TCP_RTO_MAX_MS`**: caps the wait between retransmissions, so the same
  connection resumes soon after the heal. Check its lowest value and that
  Linux 6.18, the baseline, has it.

I lean to the first, alone or with the second: it turns a silent link into an
ordinary lost one. Measure both. A timeout inside the engine is the
alternative, but the engine can't see acknowledgements, only that the kernel
took its bytes, so it would need a message of its own to probe with.

Whatever the choice:

- The library does it by default. An application that sets nothing new must
  recover, `examples/kv` included. If the bound needs an option, its 0 means a
  library default, as for `dial_timeout_ns`, not "never".
- A peer that is only slow or paused for a moment must not cost a link at each
  hiccup. State the bound and why it is what it is.
- `AF_UNIX` links don't get a TCP option (decisions/tcp-nodelay does the same).
- Decide and say what happens to stream links and to sockets that the
  application passes to `vsr_io_adopt`.
- `docs/design/io/link.md` gets the bound on recovery of an established link,
  and the choice gets a decision record with what was rejected.

No view timer, retry interval or `--settle` time grows to hide the stall.

### 3. The regression test

It runs under `make check` and fails without the fix. The simulation should be
able to show the fault: a connection that survives a partition and resumes
late, each direction at its own time, unless the socket option says otherwise.
That is a new fault mode of `include/vsr-sim.h`; the existing one, stall and
reset, stays. The test cuts, heals, and requires a commit within the stated
bound. Add the mode to a profile of the seeded campaign `tests/fuzzy/iocluster`
too, so that it meets other faults.

If the cause is in the core instead, the test belongs in `tests/regression/`
over the core's own harness.

### 4. The Jepsen test

- **The bridge partition.** `--nemesis partition` also cuts one pair of
  servers in both directions, while the third reaches both. The pair is chosen
  at random. `lein test` checks which links it cuts.
- **`:majorities-ring` stays**, since it is what set the stall off. The README
  says what it does to this service: it drops one direction of each pair, and
  TCP needs both, so with three servers it stops the whole group.
- **Sockets in the artifact.** Each run with faults keeps samples of the peer
  connections, with times, beside the servers' logs, so that the next stall
  can be read from its archive.
- **Strict again.** The mark on the `partition` run goes, and so does
  `docs/design/open/jepsen-partition-recovery.md`. The means to mark a run
  stays.

## What doesn't change

- The wire format and the protocol's rules on views and votes.
- The checker: 15 s to settle, 10 s of recovery, every transaction `:ok`.
- `tests/jepsen/cluster`, `jepsen.yml`, and when each workflow runs.

If the cause can only be fixed by changing the wire format, a protocol rule or
an existing public call, stop and ask first, with the evidence.

## How to check the whole

- Report all ten hosted partition-only baseline trials and twenty after the
  fix. For each, report its recovery verdict, time from the successful final
  heal completion to the first new group commit (or observation limit), and
  the realized targets, counts and confirmed active durations by target.
  Missing measurements are unknown. A client reply or a backup catching up
  to an already committed prefix is not a new group commit. Relate timestamps
  to history with explicit precision. Explain the loss of repeatability on
  real Linux TCP. If the cause is in the core, its regression test belongs in
  `tests/regression/`; the late-resuming transport model is not its proof.
- The regression test fails with the fix taken out.
- The regression is the main proof. Supplement it with at least 20 clean,
  comparable unmarked hosted partition-only runs in a row. At an unchanged
  independent 25% failure rate, 20 pass by luck about 0.32% of the time.
- In a run with the bridge partition, report whether the group went on
  committing during it. Two servers and a common neighbour are enough for a
  quorum, so a long gap there needs an explanation.
- The goal's pull request changes the workflow, so it runs both Jepsen
  workflows. They pass with no run marked, and so do `make check` and
  `tools/docs check`.

## If the test finds another defect

As in the last goal: don't fix it here. Write its open record with the
evidence, mark only the run that finds it, land, and report it in the result.
The stall itself may not be left marked: if it can't be fixed, stop and ask.

## Later goals, not part of this one

1. Kills and restarts under `VSR_REPLICATED`.
2. `VSR_DURABLE`, then disk faults.
3. Read barriers, snapshots, membership changes.

## Open questions

None.
