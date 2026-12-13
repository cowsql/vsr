# A design tree that tracks the code

Status: draft. Two points are settled (see "Decisions"); seven are open
below. Nothing is built yet.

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
- New design starts as a draft in a temper chat's documents and never
  lands. A `milestone`, `goal` or `change` builds it, and the work that
  builds it moves its lasting content into the tree.
- A check in CI and a review gate in temper keep the tree current as code
  changes.

## Decisions

Settled on 2026-12-13 by the owner.

1. The history docs (`docs/handover/`, `docs/changes.md`,
   `docs/implementation.md`) are deleted once their live content has moved
   into the tree. Git and the pull requests keep them.
2. Drafts are not committed to the repo. A draft lives in the documents of
   the temper chat that writes it:
   - temper saves them on the task's documents ref, with versions;
   - each offer names the documents commit it carries;
   - the `milestone` and `goal` ways hand them to the agents that build
     them (`takes = ["documents"]`).

   Consequences:
   - `docs/design/draft/` goes away.
   - `AGENTS.md` says plainly that drafts stay in chat documents, so that
     no later chat starts keeping them in the repo again.
   - The tree holds only current design and the decisions behind it.

## What is there today

| Document | Size | Kind | State |
| --- | --- | --- | --- |
| `README.md` | 6 KB | public entry point | current |
| `DESIGN.md` | 12 KB | core assumptions and invariants (public, normative) | current; core only |
| `docs/protocol.md` | 21 KB | core protocol contract (public) | maintained |
| `docs/vsr-api.md` | 34 KB | adapter reference (public) | maintained |
| `include/*.h` | 124 KB | API contracts in comments | the source of truth |
| `docs/io-design.md` | 154 KB | I/O design, plus an append-only log of 139 decisions (94 KB) | mixes current design and history |
| `docs/io-implementation.md` | 164 KB | I/O internals, formats, testing plan, contract changes, open questions | mixes current reference, plan and history |
| `docs/implementation.md` | 12 KB | status report from the core's completion | stale |
| `docs/changes.md` | 16 KB | contract changes since baseline `0ec4aa9` | history |
| `docs/development.md` | 5 KB | build and checks | mostly current |
| `docs/handover/` (17 files) | 240 KB | session handoffs from September | history |
| `docs/design/draft/fixed-shapes-counted-units.md` | 21 KB | a draft from before decision 2 | settled, not offered yet |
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
2. **Drafts** are proposals kept in a temper chat's documents (decision 2).
   - The chat writes and settles a draft, and a way builds it.
   - The change or goal that completes a draft moves its lasting content
     into the tree: the design as built, and the numbered decisions with
     their reasons and rejected alternatives.
   - A plan that is deferred, like fixed-shapes goal 2, gets a short entry
     in `open.md` naming the task whose documents hold it.
3. **Decisions** are numbered records of why the design is as it is. The
   numbers stay as they are, because code cites them (open question 2).

History is none of these and leaves the tree (decision 1).

The public contract stays where users look for it:

- `README.md`, `DESIGN.md`, `include/*.h`, `docs/protocol.md`,
  `docs/vsr-api.md`.
- The design tree points to them and does not repeat them (open
  question 1).

## The tree

```text
AGENTS.md                    guide for every agent: repo map, the three kinds,
                             the rule, the checks, drafts in chat documents
CLAUDE.md                    one line pointing at AGENTS.md
docs/design/
  README.md                  the map: area -> doc -> covered paths -> tests
  decisions.md               index of every decision number -> its doc;
                             replaced decisions as one-line stubs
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
  client.md                  src/client, include/vsr-client.h
  sim.md                     src/sim, include/vsr-sim.h
  testing.md                 test layers, oracles, harnesses in tests/lib,
                             what each layer proves, campaigns
  open.md                    every known open problem and deferred plan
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
- its decisions, if open question 2 goes that way;
- known limits, linking to `open.md`.

## Keeping it current

Three layers, from cheapest to most thorough:

1. **The rule, in `AGENTS.md`**, which every agent reads with the checkout:
   - Before changing a file, read the design doc that covers it.
   - If the change makes a sentence false, fix the sentence in the same
     change.
   - Drafts stay in chat documents. The work that builds a draft moves its
     lasting content into the tree.
2. **`make check-docs`, run in CI**: a small script that needs no new
   dependency. It fails when:
   - a file under `src/` or `include/` is covered by no design doc, or by
     more than one;
   - a path a design doc cites does not exist;
   - a `decision N` cited in code has no record;
   - a decision number is recorded twice;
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
     per landing (open question 3).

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
   - Delete `docs/handover/`, `docs/changes.md` and
     `docs/implementation.md` (decision 1).
   - Fix `docs/development.md`'s CI paragraph.
   - Rewrite the three regression comments that cite the handover.

   Check: `check-docs` passes, and nothing in the tree links to a removed
   file.
3. `io-tree`:
   - Split `io-design.md` and `io-implementation.md` into
     `docs/design/io/*.md`, and the decisions as open question 2 settles.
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
- No code changes, apart from comments that cite moved or deleted docs.

## Open questions

1. **Public contract docs** (`README.md`, `DESIGN.md`, `include/*.h`,
   `docs/protocol.md`, `docs/vsr-api.md`).
   Recommendation: they stay where they are. The tree links to them, and
   they are under the same rule.
2. **Decision log.**
   Recommendation: one number sequence for the whole project.
   - Each decision lives in the area doc it governs, in its current form.
   - `docs/design/decisions.md` indexes number to doc, and replaced
     decisions become stubs there.
   - New decisions, including the core's, continue from 140.
   - Why: the log alone is 94 KB, over the size limit, and an agent working
     on the store needs the store's decisions, not all 139.
3. **The design review gate.**
   Recommendation: add it after goals 3 and 4, once there is a tree to
   check against.
4. **Order with the fixed-shapes milestone.**
   Recommendation: fixed-shapes first, then this milestone. Stage 0 lands
   now, because it moves nothing.
5. **The fixed-shapes draft already in `docs/design/draft/`.**
   Recommendation: the chat that offers that milestone takes the draft into
   its documents. Goal 1 of that milestone deletes the file, and its
   deferred goal 2 gets an `open.md` entry naming that task.
6. **The guide's file name.**
   Recommendation: `AGENTS.md` holds the guide, and `CLAUDE.md` points to
   it.
7. **CI for doc-only changes.**
   Recommendation: keep CI on for every change, with `check-docs` in the
   same job. Don't adopt the gallery's `docs-fast-lane`.
