# Working on vsr

This is the guide for every agent working on vsr, and for people too. Read
it whole before you start. `CLAUDE.md` imports it.

## The repository

vsr is a C11 library for Viewstamped Replication: a deterministic core that
performs no I/O, and a Linux io_uring host for it.

- `include/`: the public headers.
  - `vsr.h` is the core.
  - `vsr-io.h` is the I/O host.
  - `vsr-sim.h` is its deterministic simulation.
  - `vsr-client.h` is the client bookkeeping.
- `src/`: the core (`src/*.c`), the I/O layer (`src/io/`), the simulation
  (`src/sim/`) and the client (`src/client/`). All of it is built into
  `src/libvsr.a`.
- `tests/`: `unit/`, `integration/`, `regression/`, `fuzzy/` and
  `benchmark/`, with shared harnesses in `lib/`. See `tests/README.md`.
- `examples/`: walkthroughs over an in-memory key-value store.
- `docs/`: documentation, described below.
- `tools/docs`: the check and the `which` query for the design tree.

Build and test from the repository root:

```sh
./bootstrap
mkdir -p build/asan
cd build/asan
../../configure --enable-werror
make -j"$(nproc)" check
```

`docs/development.md` lists the dependencies and the other checks.

`make check` runs every test layer and the examples under ASan and UBSan.
The tests in `XFAIL_TESTS` in `Makefile.am` reproduce open bugs and are
expected to fail. Each has an open record in `docs/design/open/`.

## Documents

There are three kinds of document, each with its own rule.

1. **Current design** describes the code on `main` as it is. It is written
   in the present tense, with no history and no plans. A change that makes
   one of its sentences false fixes that sentence in the same change.
2. **Drafts** propose work.
   - A draft lives in the documents of the temper chat that writes it,
     never in the repository.
   - Temper hands it to the goals and changes that build it.
   - The work that builds a draft moves what lasts into the design tree:
     the design as built, and its decisions.
3. **Decisions** record why the design is as it is, one file each.

History stays out of the repository: session handoffs, change logs and
status reports. Git and the pull requests keep it.

### Where current design lives

- The public contract, for users of the library: `README.md`, `DESIGN.md`,
  `include/*.h`, `docs/protocol.md` and `docs/vsr-api.md`.
- Building and checking: `docs/development.md`.
- The internal design, for the people and agents who change the code:
  `docs/design/`. `docs/design/README.md` gives its layout, record formats
  and size limits.

`tools/docs which PATH` names the area doc that covers a file, and the
decisions and open records that name it. `tools/docs check` checks the
tree: coverage, limits, links, citations and records.

`docs/design/` is being built. Most area docs are still stubs, marked
`Status: not yet migrated`; a stub names the older sections that hold its
design today, in these documents:

- `docs/io-design.md` and `docs/io-implementation.md`: the I/O layer, the
  simulation and the client.
  - They mix current design with history.
  - The decision log in `docs/io-design.md` section 10 only appends rows.
    A later decision can amend or replace an earlier one, so read the later
    rows before relying on a decision.
  - Code cites these decisions as "decision N".
- The core's internals have no internal design document yet. Read the code
  with `DESIGN.md`, `docs/protocol.md` and `docs/vsr-api.md`.

Open problems are records in `docs/design/open/`, one for each test in
`XFAIL_TESTS` among them. Section 11 of each I/O document still holds the
items those records were copied from, until those documents go.

`docs/design/draft/` holds one older draft, which its owner will remove. Add
nothing there.

### Rules for every change

- Before changing a file, read the design that covers it
  (`tools/docs which PATH`).
- If your change makes a sentence false, fix that sentence in the same
  change, wherever it is: design docs, the public docs, READMEs, header
  comments or code comments.
- Keep each Markdown file within its limit:
  - 8 KiB for a record in `docs/design/decisions/` or `docs/design/open/`;
  - 16 KiB for this guide;
  - 40 KiB for any other file.

  Split a document that would grow past its limit.
  `docs/io-design.md` and `docs/io-implementation.md` are over the limit
  and are being split; `docs/design/oversize` lists them.
- Run `tools/docs check` (or `make check-docs`) before you finish. CI runs
  it on every pull request.
- Don't grow lists. Add a file to a directory of records instead:
  - a new decision goes under `docs/design/decisions/`;
  - a new open problem goes under `docs/design/open/`;
  - a test's purpose and origin go in its own header comment.
- Cite a new decision as `decisions/<slug>`, and an open problem as
  `open/<slug>`.
- A change that closes an open problem deletes its record. If the problem
  is a bug, the change also takes its test out of `XFAIL_TESTS`.

## Conventions

- Protocol safety, explicit buffer ownership and bounded progress come
  before any other goal.
- Keep batching, capacity, durability and timing choices explicit. Measure
  what each supported choice costs instead of assuming that one setting
  suits every host.
- A test checks the code against an independent history and its own
  accounting of ownership and durability, not against a second spelling
  of the implementation's decisions.
