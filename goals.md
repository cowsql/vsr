# After the stall: faster recovery of peer links, and the temporary tracing out

Build on current `main` (read at df7b73803e4469348a704dbb0d12c2fbeaad898e). Read AGENTS.md, DESIGN.md and CODING.md first. The two goals don't depend on each other.

## resume: An established peer link works again within about a second of the network

Read AGENTS.md, DESIGN.md and CODING.md first, and work from `main` at df7b73803e4469348a704dbb0d12c2fbeaad898e or later.

### What it is for

A new primary no longer rereads its committed log (decisions/transfer-skips-committed), so a view change is short once the servers hear each other. What is left after a partition heals is the time until they do. It can be longer than the 15 s that the partition run of Jepsen allows, and that run is strict now, so some run will fail for it.

### What is known

- In Actions run 50833192350, batch 2, trial 1, the first new commit came 11.57 s after the heal. The replicas spent 23.17 s, summed over the three, waiting for a quorum of calls. One view was selected and that one was installed. In the other nine trials the first commit came within 3.1 s, mostly within 0.01 s.
- In Actions run 50812736040, batch 1, trial 5, calls queued 0.005 s after the heal were first decoded 6.4 s after it. The sockets had backed off 6 times, with a retransmission timeout of about 13 s. The link between n2 and n3 stayed silent until 19.7 s after the heal, with 7 backoffs and a timeout of 26 s.
- While packets are lost, Linux doubles the wait before each retransmission, up to 120 s. So after a cut of N seconds a connection can stay silent for about N seconds more. The cuts of the partition run are random, and some have lasted 20 to 40 s.
- The engine sets no socket option but `TCP_NODELAY`. The dial and handshake timeouts cover pending links only, and `idle_timeout_ns` doesn't close a link with queued sends.
- That trial 1 of batch 2 had this cause is an inference from its waits. Read `n*/peer-sockets.log` in its archive before relying on it.

### What changes

- **The cap.** Every TCP peer link that the engine takes over gets `TCP_RTO_MAX_MS` of 1000, the lowest value that Linux takes (checked on 7.2: 999 is refused, 1000 to 120000 are taken). It is set by a ring record as `TCP_NODELAY` is (decisions/tcp-nodelay), best effort. The library does it by default: an application that sets nothing new gets it. Check that the option exists at the Linux 6.18 baseline.
- **What it costs.** One small segment a second for each silent link during an outage. Check what the cap does to the time after which Linux gives a dead connection up (`tcp_retries2` counts retransmissions, or a time worked out from the timeout), since links would then be reset and dialed again sooner. If that happens within a normal outage, say how long the relink takes, and that it stays within the bound too.
- **Other sockets.** `AF_UNIX` links don't get it. Decide and say what happens to stream links and to sockets that the application passes to `vsr_io_adopt`.
- **The simulation.** A partitioned connection there stalls and is reset, so this fault never showed. Add a mode in which it survives and resumes late, each direction at its own next retransmission, with the doubling and the cap of the option. The mode that resets stays. Add the new one to a profile of the seeded campaign `tests/fuzzy/iocluster`.
- **The test.** Under `make check`, over the simulation: cut, heal, and require a commit within the stated bound. It fails with the option taken out.
- **Documents.** `docs/design/io/link.md` gives the bound for an established link beside the one for relinking. A decision record says why this option and not `TCP_USER_TIMEOUT` (it drops the link and pays for a new one), a timeout in the engine (it can't see acknowledgements) or a shorter `idle_timeout_ns`.

### What doesn't change

The wire format, the protocol, the settings of `examples/kv`, and the checker: 15 s to settle, 10 s of recovery, every transaction `:ok`. If the bound needs a change to a public call that exists, stop and ask.

### How to check it

- The new test fails without the option and passes with it. `make check` and `tools/docs check` pass.
- On real sockets, over `tests/jepsen/cluster` or any two network namespaces: cut a link in use for at least 20 s, heal it, and measure the time until bytes arrive, with and without the option. Report both. Where the machine allows no namespaces, make it a step of `jepsen-job.yml`, a minute at most.

### Landing

The goal lands only when all of it is in its branch. If a part can't be done, stop and ask instead of landing the rest. The hosted jobs run on the goal's own pull request into `main`, which opens only when its landing starts, so don't hold the landing to wait for them. If they haven't ended when the goal's run does, say in the result that they are unread.

## untrace: Remove the temporary tracing of the partition comparison

Read AGENTS.md, DESIGN.md and CODING.md first, and work from `main` at df7b73803e4469348a704dbb0d12c2fbeaad898e or later.

### What it is for

The tracing found and then confirmed the cause of the stall. It now costs ten extra partition runs, about 20 minutes, on each pull request that touches the Jepsen paths, and a private hook into the library from an example.

### What goes

- `jepsen-faults.yml`: the jobs `partition-baseline-1` and `partition-baseline-2`.
- `jepsen-job.yml`: the inputs `progress-traces`, `publish-kv` and `kv-artifact-id`, the output, and the steps and expressions that only serve them, the `nm` and `strings` check included.
- `configure.ac` and `Makefile.am`: `--enable-jepsen-progress-trace`, its conditional and define, and the targets that it alone needs.
- `src/jepsen-trace.h` and every hook in `src/`; `examples/kv-progress.h` and every `VSR_JEPSEN_PROGRESS_TRACE` part of `examples/`.
- In `tests/jepsen/`: `ci-progress.clj`, `progress-fixture.c`, `src/vsr/kv/progress_clock.clj`, and what `run-ci`, `ci-report.clj`, `run-ci-test` and the tests hold only for the comparison.
- The exception in `docs/design/decisions/examples-outside-make-check.md`, and the parts of `tests/jepsen/README.md` and any other document that describe the above.

### What stays

- The bridge partition, the samples of peer sockets, the report of each run's fault windows, and the means to mark a run with an open record.
- The runs of both workflows, all strict, and when they run.
- `actionlint` in `check`.

A part that serves both the comparison and an ordinary run stays. In doubt, keep what helps to read a failed ordinary run.

### How to check it

- A search of the tree for `jepsen-trace`, `JEPSEN_PROGRESS`, `progress-trace`, `partition-baseline`, `view-aggregate` and `jepsen_waiting` finds nothing.
- `src/` differs from before the tracing only by the changes that aren't tracing: compare with 3e8ef5c.
- `make check`, `tools/docs check`, `lein test` and `run-ci-test` pass. On the pull request, `check`, the fault-free Jepsen job and the fault job are there and pass, and there is no other Jepsen job.

### Landing

The goal lands only when all of it is in its branch. If a part can't be done, stop and ask instead of landing the rest. The hosted jobs run on the goal's own pull request into `main`, which opens only when its landing starts, so don't hold the landing to wait for them.
