# After the stall: faster recovery of peer links, and the temporary tracing out

The two goals don't depend on each other. The milestone's description holds the evidence behind the first.

## resume: An established peer link works again within about a second of the network

Read AGENTS.md, DESIGN.md and CODING.md first, and work from `main` at df7b73803e4469348a704dbb0d12c2fbeaad898e or later.

**Why.** While packets are lost, Linux doubles the wait before each retransmission, up to 120 s. After a cut of N seconds a TCP connection can stay silent for about N seconds more, and the engine sets no option but `TCP_NODELAY`. So the group can take longer to commit after a heal than the 15 s that the strict partition run of Jepsen allows.

**What changes**

- **The cap.** Every TCP peer link that the engine takes over gets `TCP_RTO_MAX_MS` of 1000, the lowest value Linux takes (checked on 7.2). A ring record sets it, best effort, as for `TCP_NODELAY` (decisions/tcp-nodelay). The library does it by default. Check that the option exists at the Linux 6.18 baseline.
- **What it costs.** Check whether the cap makes Linux give a dead connection up sooner (`tcp_retries2`). If that falls within a normal outage, show that the relink stays within the bound too.
- **Other sockets.** `AF_UNIX` links don't get it. Decide and say what happens to stream links and to sockets passed to `vsr_io_adopt`.
- **The simulation.** A partitioned connection there stalls and is reset. Add a mode in which it survives and resumes late, each direction at its own next retransmission, with the doubling and the option's cap. The mode that resets stays. Add the new one to a profile of `tests/fuzzy/iocluster`.
- **The test.** Under `make check`, over the simulation: cut, heal, and require a commit within the stated bound.
- **Documents.** `docs/design/io/link.md` gives the bound for an established link beside the one for relinking. A decision record says why not `TCP_USER_TIMEOUT` (it drops the link and pays for a new one), a timeout in the engine (it can't see acknowledgements) or a shorter `idle_timeout_ns`.

**What doesn't change.** The wire format, the protocol, the settings of `examples/kv` and the Jepsen checker. If the bound needs a change to an existing public call, stop and ask.

**How to check it**

- The test fails without the option and passes with it. `make check` and `tools/docs check` pass.
- On real sockets between two network namespaces: cut a link in use for at least 20 s, heal it, and measure the time until bytes arrive, with and without the option. Report both. Where the machine allows no namespaces, make it a step of `jepsen-job.yml`, a minute at most.

**Landing.** Only when all of it is in the branch: if a part can't be done, stop and ask. The hosted jobs run on the goal's own pull request into `main`, which opens only when its landing starts, so don't hold the landing to wait for them. If they haven't ended when the run does, say that they are unread.

## untrace: Remove the temporary tracing of the partition comparison

Read AGENTS.md, DESIGN.md and CODING.md first, and work from `main` at df7b73803e4469348a704dbb0d12c2fbeaad898e or later.

**Why.** The tracing found and confirmed the cause of the stall. It now costs ten extra partition runs, about 20 minutes, on each pull request that touches the Jepsen paths, and a private hook into the library from an example.

**What goes**

- `jepsen-faults.yml`: the jobs `partition-baseline-1` and `partition-baseline-2`.
- `jepsen-job.yml`: the inputs `progress-traces`, `publish-kv` and `kv-artifact-id`, the output, and what only serves them, the `nm` and `strings` check included.
- `configure.ac` and `Makefile.am`: `--enable-jepsen-progress-trace`, its conditional and define, and the targets that it alone needs.
- `src/jepsen-trace.h` and every hook in `src/`; `examples/kv-progress.h` and every `VSR_JEPSEN_PROGRESS_TRACE` part of `examples/`.
- In `tests/jepsen/`: `ci-progress.clj`, `progress-fixture.c`, `src/vsr/kv/progress_clock.clj`, and what `run-ci`, `ci-report.clj`, `run-ci-test` and the tests hold only for the comparison.
- The exception in `docs/design/decisions/examples-outside-make-check.md`, and what `tests/jepsen/README.md` and other documents say of the above.

**What stays**

- The bridge partition, the samples of peer sockets, the report of each run's fault windows, and the means to mark a run with an open record.
- The strict runs of both workflows, and when they run. `actionlint` in `check`.
- Any part that serves both the comparison and an ordinary run. In doubt, keep what helps to read a failed ordinary run.

**How to check it**

- A search of the tree for `jepsen-trace`, `JEPSEN_PROGRESS`, `progress-trace`, `partition-baseline`, `view-aggregate` and `jepsen_waiting` finds nothing.
- `src/` differs from 3e8ef5c only by changes that aren't tracing.
- `make check`, `tools/docs check`, `lein test` and `run-ci-test` pass. The pull request shows `check`, the fault-free Jepsen job and the fault job, passing, and no other Jepsen job.

**Landing.** Only when all of it is in the branch: if a part can't be done, stop and ask. The hosted jobs run on the goal's own pull request into `main`, which opens only when its landing starts, so don't hold the landing to wait for them.
