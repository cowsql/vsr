# A design tree that tracks the code

Status: draft, open questions below. Nothing is built yet.

## What this is for

Agents working on vsr through temper start from the checkout's documents.
Today those documents mix four kinds of text: public contracts, current
design, plans, and session history. Some of it is false about the code on
`main`, and the two largest files (about 155 KB and 165 KB) are too big to
read whole. An agent can't tell which sentences it can trust.

After this work:

- One tree, `docs/design/`, describes `main` as it is. Every source file is
  covered by exactly one design doc, and each doc is small enough to read
  whole.
- New design starts as a draft in `docs/design/draft/`. It is settled in a
  temper chat, built by the `milestone`, `goal` or `change` way, and folded
  into the tree by the change that builds it.
- A check in CI and a review gate in temper keep the tree current as code
  changes.

## What is there today

| Document | Size | Kind | State |
| --- | --- | --- | --- |
| `README.md` | 6 KB | public entry point | current |
| `DESIGN.md` | 12 KB | core assumptions and invariants (public, normative) | current; core only |
| `docs/protocol.md` | 21 KB | core protocol contract (public) | maintained |
| `docs/vsr-api.md` | 34 KB | adapter reference (public) | maintained |
| `include/*.h` | 124 KB | API contracts in comments | the source of truth |
| `docs/io-design.md` | 154 KB | I/O design, plus an append-only log of 139 decisions | mixes current design and history |
| `docs/io-implementation.md` | 164 KB | I/O internals, formats, testing plan, contract changes, open questions | mixes current reference, plan and history |
| `docs/implementation.md` | 12 KB | status report from the core's completion | stale |
| `docs/changes.md` | 16 KB | contract changes since baseline `0ec4aa9` | history |
| `docs/development.md` | 5 KB | build and checks | mostly current |
| `docs/handover/` (17 files) | 240 KB | session handoffs from September | history |
| `docs/design/draft/fixed-shapes-counted-units.md` | 21 KB | temper draft (milestone plan) | live, not started |
| `tests/README.md`, `tests/regression/README.md`, `tests/fuzzy/KNOWN_FAILURES.md`, `tests/benchmark/README.md`, `examples/README.md` | | local indexes | current; the regression table is a good model |

Drift found in a first pass:

1. `docs/implementation.md` says `make check` runs 47 programs (10 unit,
   15 integration, 14 regression), and that the implementation is complete.
   `Makefile.am` now has 26 unit, 22 integration and 20 regression
   programs, two of them open bugs in `XFAIL_TESTS`. The page predates the
   whole I/O layer.
2. `docs/development.md` says CI runs Clang, GCC, sanitizers, lint, static
   analysis, Valgrind, fuzzing, coverage and `distcheck`. Since commit
   `0901018`, `.github/workflows/ci.yml` runs one Clang build and
   `make check`.
3. `docs/io-design.md` decision 5 still reads "Kernel 7.2 and liburing 2.15
   baseline". Decisions 52 (liburing dropped) and 53 (Linux 6.18 baseline)
   replaced it. The log is append-only, so the answer to any question
   depends on every later row.
4. `docs/handover/README.md` lists work-in-progress branches and next steps
   ("finish the snapshot module", "engine part 2"). That work is on `main`
   now, and the branches are gone.
5. The core's internals (about 9,200 lines in `src/*.c`: `transition.c`,
   `protocol.c`, `checkpoint.c`, `epochs.c`, `reads.c` and others) have
   contract docs but no internal design doc. The I/O layer has two docs of
   more than 150 KB.
6. Open problems are spread over six places:
   - `io-design.md` section 11;
   - `io-implementation.md` section 11;
   - the handover "Open items";
   - the `XFAIL` rows of `tests/regression/README.md`;
   - `KNOWN_FAILURES.md`;
   - the fixed-shapes draft.

Anchors that code relies on:

- Comments in `src/`, `include/` and `tests/` cite io-design decision
  numbers 312 times, and they name `io-design.md` or
  `io-implementation.md` sections about 55 times.
- Three regression tests cite `docs/handover/engine-phase-2.md`.
- Any move has to keep these citations resolvable or rewrite them.

## The model: three kinds of document

1. **Current design** (`docs/design/`) describes `main`. It is written in
   the present tense, with no history, no plans and no session story.
   - Rule: a change that makes a sentence false fixes that sentence in the
     same change.
   - Rationale stays only as a short "why" next to the choice it explains.
2. **Drafts** (`docs/design/draft/`) are proposals. A temper chat writes and
   settles one, and a way builds it. The change or goal that completes a
   draft moves its lasting content into the tree and deletes the draft.
   This is how the fixed-shapes draft is already kept.
3. **Decisions** (`docs/design/io/decisions.md`, later one per area if
   needed) are numbered records of why. The numbers stay as they are,
   because code cites them.
   - Each record holds the decision as it stands now. A later decision
     that amends it is folded into its text.
   - A decision that was replaced shrinks to a stub, `5. Replaced by 52
     and 53.`, so that old citations still resolve.

History is none of these: the handovers, the change log since the baseline
and the completion status report. Git and the pull requests keep it (open
question 1).

The public contract stays where users look for it:

- `README.md`, `DESIGN.md`, `include/*.h`, `docs/protocol.md`,
  `docs/vsr-api.md`.
- The design tree points to them and does not repeat them (open
  question 2).

## The tree

```text
AGENTS.md                    guide for every agent: repo map, the three kinds,
                             the rule, the checks, where drafts go
CLAUDE.md                    one line pointing at AGENTS.md
docs/design/
  README.md                  the map: area -> doc -> covered paths -> tests
  core/
    overview.md              step loop, arena plan, ownership, leases
                             (core.c, owned.c, objects.c, checked.c, extension.c)
    validate.md              validate.c
    replication.md           normal case, view change (protocol.c)
    transition.md            state transfer, recovery (transition.c)
    checkpoint.md            checkpoint.c
    epochs.md                epochs.c
    reads.md                 reads.c
  io/
    overview.md              architecture, executor seam, ownership model,
                             source layout, memory model
    codec.md                 codec, wire, cursor, crc32c, wire format
    link.md                  links, handshakes, send and receive paths
    stream.md                bulk streams
    store.md                 store design, write path, indexes
    store-format.md          on-disk format, recovery, freeing
    snapshot.md              snapshot.c
    engine.md                engine, loop, replica, pool, slots, deadlines
    uring.md                 executor contract, io_uring executor, uapi
    decisions.md             decisions 1-139 and later, kept current
  client.md                  src/client, include/vsr-client.h
  sim.md                     src/sim, include/vsr-sim.h
  testing.md                 test layers, oracles, harnesses in tests/lib,
                             what each layer proves, campaigns
  open.md                    every known open problem, in one place
  draft/                     proposals not yet built
```

The file split is a starting point. The rule behind it is one doc per area
that an agent touches together, each at most about 40 KB (about 10k tokens),
so it can be read whole. A doc that grows past that splits.

Each doc opens with the same block:

```text
# Store

Covers: `src/io/store.c`, `src/io/store.h`
Contract: `include/vsr-io.h` (store options); docs/vsr-api.md "Indexed storage"
Tests: `tests/unit/store.c`, `tests/fuzzy/recovery.c`, `tests/integration/uring_faults.c`
Decisions: 15-18, 36, 42, 50, 69, 88-91, 112, 124
```

Then it has these sections:

- purpose;
- invariants, numbered so that tests and comments can cite them;
- how it works;
- its edges with neighbouring modules;
- failure handling;
- the tests that prove it;
- known limits, linking to `open.md`.

## Keeping it current

Three layers, from cheapest to most thorough:

1. **The rule, in `AGENTS.md`**, which every agent reads with the checkout:
   - Before changing a file, read the design doc that covers it.
   - If the change makes a sentence false, fix the sentence in the same
     change.
   - A goal that builds a draft moves the draft's lasting content into the
     tree, and the last goal deletes the draft.
2. **`make check-docs`, run in CI**: a small script that needs no new
   dependency. It fails when:
   - a file under `src/` or `include/` is covered by no design doc, or by
     more than one;
   - a path a design doc cites does not exist;
   - a `decision N` cited in code has no record in `decisions.md`;
   - a link inside `docs/` points to a missing file;
   - a design doc is over the size limit.

   It can't judge meaning. It catches dead references and files with no
   doc.
3. **A design review gate in temper**, built like the gallery's
   `second-opinion` way: a `design` gate with its own charter
   (`.temper/charters/design-reviewer.md`, `settings = "reviewer"`).
   - It reads the diff and the docs that cover the touched paths.
   - It asks for changes when the diff makes a doc false or leaves new
     behaviour undocumented.
   - It is added to `change`, and to `goal` and `milestone` at the goal's
     landing into `main`. Those ways have no review gate today, so a whole
     goal branch is checked once.
   - This is the only layer that checks meaning. It costs one more review
     per landing (open question 4).

## Where to start

### Stage 0: the convention (this chat, `land`)

Small and landable now. After it, every later agent works under the rule.

- `AGENTS.md` and `CLAUDE.md`, as above.
- `docs/design/README.md`: the map, with a row for every planned doc. Rows
  not yet written point to where the content is today (for example
  "not yet migrated: `docs/io-implementation.md` section 6.4").
- Move nothing yet.

Check: the map has a row for every file under `src/` and `include/`.

### Stage 1: the migration (`milestone`, a goal each)

1. `docs-check`:
   - the `make check-docs` script and its CI step;
   - `Covers:` blocks in stub docs, with an allowlist of uncovered paths
     that later goals shrink to empty.

   Check: CI fails on an uncovered file, a dead path and a missing
   decision.
2. `history`:
   - Move the live parts of the history docs (open items, `XFAIL` bugs,
     campaign recipes, the delegation notes) into `open.md` and
     `testing.md`.
   - Remove `docs/handover/`, `docs/changes.md` and
     `docs/implementation.md` (open question 1).
   - Fix `docs/development.md`'s CI paragraph.
   - Rewrite the three regression comments that cite the handover.

   Check: `check-docs` passes, and nothing in the tree links to a removed
   file.
3. `io-tree`:
   - Split `io-design.md` and `io-implementation.md` into `docs/io/*.md`
     and `decisions.md`.
   - The agent reads the code each doc covers and corrects what it finds
     false. A wrong doc gets fixed. Wrong code gets an entry in `open.md`,
     not a code change.
   - Rewrite the about 55 comments that cite those two files by section.

   Check: `check-docs` passes with the `io` paths covered, and a second
   agent's review of each doc against its code finds nothing false. This
   goal may need to be two or three goals (network, storage,
   engine/executor/sim/client).
4. `core-tree`: write the core's internal docs from `src/*.c`. This is new
   writing; the contract docs stay as they are.

   Check: same as goal 3.
5. `design-gate`: the way and charter changes for layer 3. This is done in
   a chat, shown as `view` blocks, and landed by `land` with the owner's
   sign-off.

   Check: `read_ways copy` is clean, and a trial change that skips a doc
   update gets "request changes".

Order: 1, then 2, then 3 and 4 in either order, then 5. Goal 2 removes the
most misleading text for the least work.

## What does not change

- The public contract docs keep their places, roles and links: `README.md`,
  `DESIGN.md`, `include/*.h`, `docs/protocol.md`, `docs/vsr-api.md`.
- `docs/development.md`, `tests/README.md`, `tests/regression/README.md`,
  `tests/benchmark/README.md`, `examples/README.md` and
  `src/io/uapi/README.md` stay, apart from fixes.
- Decision numbers.
- No code changes, apart from comments that cite moved docs.

## Open questions

1. **History docs** (`docs/handover/`, `docs/changes.md`,
   `docs/implementation.md`).
   Recommendation: move their live content into the tree, then delete
   them. Git and the pull requests keep them. Anything left in the tree
   gets grepped and read as current: the handover still says the snapshot
   module is unfinished. The alternative is a frozen `docs/history/`, left
   out of the checks.
2. **Public contract docs.**
   Recommendation: they stay where they are. The design tree links to
   them, and they are under the same rule.
3. **Decision log.**
   Recommendation: keep the numbers. Each record holds its current form,
   and replaced decisions become stubs. Code cites 312 decision numbers.
4. **The design review gate.**
   Recommendation: add it, but only after goals 3 and 4, once there is a
   tree to check against. The alternative is to rely on the rule and
   `check-docs` alone.
5. **Order with the fixed-shapes milestone.**
   Its doc steps edit `vsr-api.md`, `io-implementation.md` section 6.1,
   `io-design.md` decisions and `changes.md`, and goal 3 would move them.
   Recommendation: don't run the two at the same time. Either one is fine
   to go first. If this tree goes first, amend that draft's doc steps to
   "update the covering design doc".
6. **The guide's file name.**
   Recommendation: `AGENTS.md` holds the guide, and `CLAUDE.md` points to
   it, so that any agent tool finds it.
