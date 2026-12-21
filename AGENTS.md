# Working on vsr

This is what every agent working on vsr must know, whatever the task.
`CLAUDE.md` imports it.

vsr is a C11 library for Viewstamped Replication: a deterministic core that
performs no I/O, a Linux io_uring host for it, a simulation of that host's
kernel interface, and client bookkeeping.

## Read the guide for your work

- **Design:** read [DESIGN.md](DESIGN.md) before you plan work, write or
  review a design, or edit anything under `docs/`.
- **Code:** read [CODING.md](CODING.md) before you change or review code,
  tests or the build.

Work that does both needs both.

## Where things are

| Path | Holds |
| --- | --- |
| `include/` | the public headers: `vsr.h` (core), `vsr-io.h` (io_uring host), `vsr-sim.h` (simulation), `vsr-client.h` (client) |
| `src/` | the core; `src/io/`, `src/sim/` and `src/client/` hold the other parts |
| `tests/` | `unit/`, `integration/`, `regression/`, `fuzzy/`, `benchmark/`, runnable walkthroughs of the core in `walkthroughs/`, shared harnesses in `lib/`, and `jepsen/`, a Jepsen test of `examples/kv` run in separate CI jobs, not by `make check` |
| `examples/` | real-world applications of the public API, which `make check` doesn't build: a key-value service, `examples/kv` |
| `docs/design/` | the internal design, its decisions and its open problems |
| `docs/protocol.md`, `docs/vsr-api.md` | the public contract, with the headers |

`tools/docs which PATH` names the design doc that covers a file, and the
decisions and open problems that name it. Start there, not by browsing.

`README.md`, `examples/README.md`, `tests/jepsen/README.md`,
`tests/walkthroughs/README.md` and `docs/development.md` are written for
people. Don't read them to get started; open one only when your change makes it
false or a guide sends you there.

## Rules for all work

- Protocol safety, explicit buffer ownership and bounded progress come
  before any other goal.
- The documents describe the code as it is. A change that makes a sentence
  false, in any document or comment, fixes it in the same change.
- Report every place where the code and the design disagree, whether you
  found it or made it, to whoever gave you the work.
- Keep history out of the repository: no change logs, status reports or
  session notes. Git and the pull requests keep it.
