# A design tree that tracks the code

Status: settled.

- Stage 0 landed on `main` at `1e95706` (`AGENTS.md`, `CLAUDE.md`,
  `docs/design/README.md`).
- Stage 1, the milestone of eleven goals now listed in
  `goals-migration.md` beside this file, ran as task 105, goals 106-116.
  All eleven landed, the last at `13a9af2`.
- The design review gate is written in this chat's copy. The owner is
  still deciding whether to land it.
- First, a one-off audit of the tree against the code runs as a
  milestone: `drift-audit.md` and `goals.md` beside this file.

The first offer's `goals-migration.md` had a blank line between each heading and its
`After:` line, so the goals started with no dependencies. The owner then
added them with `task amend`, in the order above. The goals that were
waiting got answers that temper holds until their prerequisite lands.
`goals-migration.md` is now fixed, with each `After:` line directly under its
heading.

## What this is for

Agents working on vsr through temper start from the checkout's documents.
Today those documents mix four kinds of text: public contracts, current
design, plans, and session history. Some of it is false about the code on
`main`, and the two largest files (about 155 KB and 165 KB) are too big to
read whole. An agent can't tell which sentences it can trust.

After this work:

- One tree, `docs/design/`, describes `main` as it is. Every source file is
  covered by exactly one design doc, and every doc is small enough to read
  whole.
- New design starts as a draft in a temper chat's documents and never
  lands. The work that builds it moves its lasting content into the tree.
- Code enforces the size limits and the cross-references (`tools/docs
  check`, in CI).
- Parallel work adds files instead of editing shared ones, so goals that
  run side by side don't conflict.

## Decisions

Settled on 2026-12-13 by the owner, or by the chat within the owner's rules
where noted.

1. The history docs (`docs/handover/`, `docs/changes.md`,
   `docs/implementation.md`) are deleted once their live content has moved
   into the tree. Git and the pull requests keep them.
2. Drafts are not committed to the repository. A draft lives in the
   documents of the temper chat that writes it:
   - temper saves them on the task's documents ref, with versions;
   - each offer names the documents commit it carries;
   - the `milestone` and `goal` ways hand them to the agents that build
     them.
3. The public contract docs stay where they are: `README.md`, `DESIGN.md`,
   `include/*.h`, `docs/protocol.md`, `docs/vsr-api.md`. The tree links to
   them, and the same rule applies to them.
4. The owner's layout rules hold for every kind of document:
   - the layout minimizes conflicts between goals that run in parallel;
   - no document grows without bound, and code checks this;
   - a conflict is acceptable only when it can be settled mechanically.

   The chat chose the layout below to meet them.
5. Decisions become one file per decision, named by a slug, not a number
   (the chat's choice under rule 4):
   - The 139 numbered I/O decisions are converted and their 312 citations
     in code are rewritten.
   - A wholly replaced decision gets no file of its own. Its record of
     what was rejected moves into the decision that replaced it.
6. The design review gate comes after the milestone, once there is a tree
   to check against. It is set up in a chat.
7. This migration goes first. The fixed-shapes milestone is out of scope:
   - the owner will reschedule or steer it;
   - its draft stays in `docs/design/draft/` until its own milestone
     removes it;
   - the checks skip that directory.
8. `AGENTS.md` holds the guide. `CLAUDE.md` imports it.
9. A change that touches only docs runs only the docs checks, with no
   build and no tests.

## What is there today

| Document | Size | Kind | State |
| --- | --- | --- | --- |
| `README.md` | 6 KB | public entry point | current |
| `DESIGN.md` | 12 KB | core assumptions and invariants (public) | current; core only |
| `docs/protocol.md` | 21 KB | core protocol contract (public) | maintained |
| `docs/vsr-api.md` | 34 KB | adapter reference (public) | maintained |
| `include/*.h` | 124 KB | API contracts in comments | the source of truth |
| `docs/io-design.md` | 154 KB | I/O design, and an append-only log of 139 decisions (94 KB) | current design mixed with history |
| `docs/io-implementation.md` | 164 KB | I/O internals, formats, testing plan, contract changes, open questions | current reference mixed with plan and history |
| `docs/implementation.md` | 12 KB | status report from the core's completion | stale |
| `docs/changes.md` | 16 KB | contract changes since baseline `0ec4aa9` | history |
| `docs/development.md` | 5 KB | build and checks | its CI paragraph is false |
| `docs/handover/` (17 files) | 240 KB | session handoffs from September | history |
| `tests/README.md` | 13 KB | test layers, and a list of every test | the list grows without bound |
| `tests/regression/README.md` | 10 KB | a row per regression test | grows without bound |
| `tests/fuzzy/KNOWN_FAILURES.md` | 1 KB | failures the scheduler found; empty | a list that grows |

Drift found in a first pass:

1. `docs/implementation.md` says `make check` runs 47 programs and that the
   implementation is complete. `Makefile.am` now has 26 unit, 22
   integration and 20 regression programs, two of them open bugs in
   `XFAIL_TESTS`.
2. `docs/development.md` says CI runs Clang, GCC, sanitizers, lint, static
   analysis, Valgrind, fuzzing, coverage and `distcheck`. Since commit
   `0901018`, CI runs one Clang build and `make check`.
3. In `docs/io-design.md`, decision 5 still reads "Kernel 7.2 and liburing
   2.15 baseline". Decisions 52 and 53 replaced it.
4. `docs/handover/README.md` lists work-in-progress branches and next
   steps. That work is on `main` now, and the branches are gone.
5. The core's internals (about 9,200 lines in `src/*.c`) have contract docs
   but no internal design doc.
6. Open problems are spread over six places.

Anchors that code relies on:

- Code comments cite decision numbers 312 times, all in the form
  `decision N`.
- They name `io-design.md` or `io-implementation.md` sections about 55
  times.
- Three regression tests cite `docs/handover/engine-phase-2.md`.

## Layout rules

These rules carry out decision 4. `docs/design/README.md` and `AGENTS.md`
state them for every agent.

1. **Collections are directories of small records, never growing lists.**
   - Decisions: `docs/design/decisions/<slug>.md`, one file each.
   - Open problems: `docs/design/open/<slug>.md`, one file each, deleted by
     the change that closes the problem.
   - Tests: each test file's header comment says what it checks and where
     it came from. No README keeps a row per test.

   Adding to a collection adds a file, so two goals never edit the same
   list.
2. **No hand-kept index.** Files carry their own links (`Covers:`,
   `Governs:`, `Affects:`), and `tools/docs which PATH` derives the map on
   demand. No generated file is committed, so nothing needs a merge hook.
   If a generated file is ever committed, `.temper/hooks/merge` should
   regenerate it.
3. **Every Markdown file has a size limit, checked by code.**
   - Records (`decisions/`, `open/`): 8 KiB.
   - `AGENTS.md`: 16 KiB, because every agent reads it on every run.
   - Every other tracked Markdown file: 40 KiB (about 10k tokens), so it
     can be read whole.
   - A document that reaches its limit splits.
   - `docs/design/oversize` lists the files still over their limit while
     the migration runs. An entry must exist and must still be over its
     limit, so the list can only shrink. The last goal deletes it.
4. **Ownership is disjoint.**
   - Each file under `src/`, `include/` and `tests/lib/` is covered by
     exactly one area doc.
   - A decision record belongs to the area doc that covers the first path
     on its `Governs:` line. Only work on that area edits it. Other work
     that finds it wrong adds an open record of kind `doc` instead.
5. **Citations are paths.**
   - Code and docs cite a decision as `decisions/<slug>` and an open record
     as `open/<slug>`, for example "the ring rule (decisions/ring-rule)".
   - The check resolves each one to `docs/design/<that>.md`. Prose such as
     "a decision to..." can't be mistaken for a citation.

What can still conflict:

- Two goals that change the same area doc. That is a content conflict,
  like two changes to the same code, and the goals below avoid it.
- Two new records that pick the same slug. That is an add/add conflict on
  one path, visible at once, and settled by renaming one.

## The tree

```text
AGENTS.md                    the guide for every agent
CLAUDE.md                    imports AGENTS.md
docs/design/
  README.md                  layout, record formats, limits, citation forms
  core/                      the core: src/*.c, include/vsr.h
  io/                        the I/O layer: src/io/, include/vsr-io.h
  client.md                  src/client/, include/vsr-client.h
  sim.md                     src/sim/, include/vsr-sim.h
  testing.md                 test layers, oracles, harnesses in tests/lib/
  decisions/<slug>.md        one decision each
  open/<slug>.md             one open problem or deferred plan each
  oversize                   files still over their limit (migration only)
  draft/                     the paused fixed-shapes draft; skipped by checks
tools/docs                   the checks and the `which` query
```

### Coverage

| Area doc | Covers |
| --- | --- |
| `core/overview.md` | `include/vsr.h`, `src/core.c`, `src/internal.h`, `src/owned.c`, `src/objects.c`, `src/objects.h`, `src/checked.c`, `src/checked.h`, `src/extension.c`, `src/extension.h` |
| `core/validate.md` | `src/validate.c`, `src/validate.h` |
| `core/reads.md` | `src/reads.c`, `src/reads.h` |
| `core/replication.md` | `src/protocol.c`, `src/protocol.h` |
| `core/transition.md` | `src/transition.c`, `src/transition.h` |
| `core/checkpoint.md` | `src/checkpoint.c`, `src/checkpoint.h` |
| `core/epochs.md` | `src/epochs.c`, `src/epochs.h` |
| `io/overview.md` | `include/vsr-io.h` |
| `io/codec.md` | `src/io/codec.c`, `src/io/codec.h`, `src/io/wire.h`, `src/io/cursor.c`, `src/io/cursor.h`, `src/io/crc32c.c`, `src/io/crc32c.h` |
| `io/link.md` | `src/io/link.c`, `src/io/link.h` |
| `io/stream.md` | `src/io/stream.c`, `src/io/stream.h` |
| `io/store.md` | `src/io/store.c`, `src/io/store.h` |
| `io/store-format.md` | nothing (the store's on-disk format and recovery; `io/store.md` links it) |
| `io/snapshot.md` | `src/io/snapshot.c`, `src/io/snapshot.h` |
| `io/engine.md` | `src/io/engine.c`, `src/io/engine.h`, `src/io/loop.c`, `src/io/replica.c`, `src/io/pool.c`, `src/io/pool.h`, `src/io/slots.c`, `src/io/slots.h`, `src/io/deadline.c`, `src/io/deadline.h` |
| `io/uring.md` | `src/io/uring.c`, `src/io/uring.h`, `src/io/uapi/io_uring.h`, `src/io/uapi/io_uring/zcrx.h`, `src/io/uapi/README.md` |
| `client.md` | `include/vsr-client.h`, `src/client/client.c` |
| `sim.md` | `include/vsr-sim.h`, `src/sim/sim.h`, `src/sim/world.c`, `src/sim/net.c`, `src/sim/disk.c`, `src/sim/exec.c` |
| `testing.md` | every file in `tests/lib/` |

A new source file joins an area by being added to that doc's `Covers:`
line. The check fails until it is.

### Where old content goes

| Old | New |
| --- | --- |
| io-design 1 Purpose and scope; 3 Architecture; 4 Ownership model | `io/overview.md` |
| io-design 2 Platform baseline | `io/uring.md` |
| io-design 5 Links, nodes and authorization; Handshake modes and threat model | `io/link.md` |
| io-design 5 Wire format | `io/codec.md` |
| io-design 5 Bulk streams | `io/stream.md` |
| io-design 6 Records and recovery | `io/store-format.md` |
| io-design 6 Write path; Replicated mode; Indexes; Tunables | `io/store.md` |
| io-design 7 Application boundary, except Joint snapshot ops | `io/engine.md` |
| io-design 7 Joint snapshot ops | `io/snapshot.md` |
| io-design 8 Client | `client.md` |
| io-design 9 Simulation and testing | `sim.md`, `testing.md` |
| io-design 10 Decision log | `decisions/` |
| io-design 11 Open items | `open/`; the implementation order is dropped |
| io-implementation 1 Source layout; 2 Memory model | `io/overview.md` |
| io-implementation 3 Cursor, CRC32C, Codec; 4 Wire format | `io/codec.md` |
| io-implementation 3 Pool, Slots, Deadlines, Engine; 7 Engine internals | `io/engine.md` |
| io-implementation 3 Links | `io/link.md` |
| io-implementation 3 Streams | `io/stream.md` |
| io-implementation 3 Store; 6.1 to 6.3 | `io/store.md` |
| io-implementation 5 Store format; 6.4 Recovery; 6.5 Freeing | `io/store-format.md` |
| io-implementation 3 Snapshots | `io/snapshot.md` |
| io-implementation 3 Executor: io_uring; 8 Executor contract | `io/uring.md` |
| io-implementation 3 Simulation | `sim.md` |
| io-implementation 3 Client | `client.md` |
| io-implementation 9 Testing plan | `testing.md`; its per-test rows go into each test's header comment |
| io-implementation 10 Contract changes | dropped (history; the decisions hold the reasons) |
| io-implementation 11 Open questions | `open/` |
| implementation.md Engineering priorities | `AGENTS.md`, "Conventions" |
| implementation.md Work sequence; Validation obligations; Campaigns; Coverage of the validation matrix | `testing.md`, where still true |
| implementation.md Current status | dropped |
| changes.md | dropped |
| handover/ Open items | `open/` |
| handover/ everything else | dropped |
| tests/fuzzy/KNOWN_FAILURES.md | its convention goes into `docs/design/README.md` "Open problems"; the file is deleted |
| tests/regression/README.md rows | each test's header comment; the README keeps the conventions |
| tests/README.md per-test lists | dropped (`Makefile.am` and the test headers list the tests); layers, conventions and scheduler profiles stay |

Sizes after the move, from today's section sizes:

- `io/overview.md`: about 28 KB.
- `io/store-format.md`: about 24 KB.
- `io/link.md`: about 23 KB.
- `io/store.md`: about 23 KB.
- `io/uring.md`: about 22 KB.
- `io/engine.md`: about 25 KB.
- Every other doc: under 15 KB.
- Decisions: about 680 bytes each.

## Record formats

An area doc opens with a fixed block:

```text
# Store

Covers: `src/io/store.c`, `src/io/store.h`
Contract: `include/vsr-io.h`; docs/vsr-api.md "Indexed storage"
Tests: `tests/integration/uring_faults.c`, `tests/fuzzy/recovery.c`
```

Then it has these sections:

- purpose;
- invariants, numbered so that tests and comments can cite them;
- how it works;
- its edges with neighbouring areas;
- failure handling;
- the tests that prove it;
- known limits, citing `open/` records.

It is written in the present tense, with no history and no plans. Decisions
that govern its files are listed by `tools/docs which`, not by the doc. A
stub made during the migration has the same block plus `Status: not yet
migrated`, naming the old sections that hold its content.

A decision, `docs/design/decisions/<slug>.md`:

```text
# The tail ring holds write-behind, pins, two records, two headers and a block

Governs: `src/io/store.c`
Formerly: io-design decisions 36, 42, 69

The decision as it stands now.

Why: the reasons.

Rejected: the alternatives, and why each lost.
```

A slug is lowercase letters, digits and hyphens, 3 to 48 characters,
naming the subject. `Formerly:` appears only on converted decisions, so a
reader of an old commit or pull request can follow a number. When a
decision is replaced, the change deletes its record and rewrites its
citations to the replacement.

An open problem, `docs/design/open/<slug>.md`:

```text
# A dead backup stops the primary applying

Kind: bug
Affects: `src/protocol.c`
Test: `tests/regression/dead_backup_apply`

What is wrong or missing, how it shows, and what would close it.
```

- `Kind` is one of these:
  - `bug`: the code is wrong.
  - `gap`: something is missing.
  - `question`: a choice not yet made.
  - `deferred`: a plan put off; its `Plan:` line names the task whose
    documents hold it.
  - `doc`: a document is wrong outside the area that found it.
- `Test:` names a test in `XFAIL_TESTS`. Every XFAIL test has exactly one
  open record.
- The change that closes the problem deletes the record and, for a bug,
  takes the test out of `XFAIL_TESTS`.

## The checks

`tools/docs` is POSIX `sh` using only `git`, `grep`, `sed` and `awk`, and is
clean under ShellCheck. It needs no configure step. It has two commands:

- `tools/docs check` prints one line per problem and exits nonzero if
  there is any.
- `tools/docs which PATH...` prints, for each path, the area doc that
  covers it, the decision records that govern it and the open records that
  affect it.

`make check-docs` runs `tools/docs check`.

The check fails when:

1. a tracked file under `src/`, `include/` or `tests/lib/` is covered by no
   area doc, or by more than one;
2. a path on a `Covers:`, `Governs:`, `Affects:` or `Tests:` line does not
   exist (a `Test:` line names a test program and is checked by 5);
3. a relative Markdown link in a tracked Markdown file points to a missing
   file;
4. a `decisions/<slug>` or `open/<slug>` citation in any tracked file has
   no record;
5. a test in `XFAIL_TESTS` has no open record, or an open record's `Test:`
   is not in `XFAIL_TESTS`;
6. a Markdown file is over its limit and not listed in `oversize`, or an
   `oversize` entry is missing or under its limit;
7. a record lacks its title or one of its required lines;
8. turned on by the `decisions` goal: a numeric citation (`decision N`,
   `decisions N and M`) remains in a tracked file other than the two old
   I/O documents;
9. turned on by the `finish-tree` goal: a `Status: not yet migrated` stub
   remains.

Scope:

- `docs/design/draft/` is skipped entirely.
- Files listed in `oversize` are skipped by every check except 6.
- Goal `docs-check` may exempt, inside the tool, a document that goal
  `history` deletes, until then.

## CI

There is one workflow, `.github/workflows/ci.yml`, on `pull_request` as
today, with two jobs:

- `docs` runs `tools/docs check` on every pull request. It installs no
  packages.
- `build` starts by listing the files the pull request changes against its
  base:
  - If every one matches `*.md` or `docs/**`, its remaining steps are
    skipped and the job passes.
  - Otherwise it bootstraps, configures and runs `make check`, as today.

Every pull request reports the same two checks, so nothing waits for a
check that never runs, whatever temper's landing expects. A change to
`tools/docs` or to the workflow runs the build too.

## Where to start

### Stage 0: the convention (the chat, `land`)

This moves nothing and changes no code:

- `AGENTS.md`;
- `CLAUDE.md`;
- `docs/design/README.md`, with the layout rules and record formats above.

`AGENTS.md` says plainly which of today's documents are current and which
are history, so agents are warned from the day it lands.

### Stage 1: the milestone

These are the eleven goals in `goals-migration.md`. Their order:

```text
docs-check
├── history ── decisions ──┬── io-network
│                          ├── io-storage
│                          ├── io-engine
│                          └── io-sim-client ──┐
├── core-state ────────────────────────────────┤
├── core-replication ──────────────────────────┤
└── core-lifecycle ────────────────────────────┴── finish-tree
```

Why this order:

- `history` goes before `decisions` because both rewrite comments in the
  two XFAIL regression tests (`held_store_deadline.c` cites the handover
  on line 11 and decision 71 on line 16).
- The I/O goals go after `decisions` so that they cite slugs.
- The core goals need only the stubs, so they start right after
  `docs-check`.
- No goal edits `docs/io-design.md` or `docs/io-implementation.md`, apart
  from `finish-tree`, which deletes them. That keeps every parallel goal
  off the two big files.

### After the milestone: the design review gate (a chat)

- A `design` gate is added to `change`, and to `goal` and `milestone` at
  the goal's landing into `main`.
- It has its own charter, `.temper/charters/design-reviewer.md` with
  `settings = "reviewer"`.
- It reads the diff, and the docs that `tools/docs which` names for the
  touched paths. It asks for changes when the diff makes a doc false or
  leaves new behaviour undocumented.
- It is shown as `view` blocks and lands by `land` with the owner's
  sign-off.

As built, in chat 103's copy:

- `.temper/ways.toml` offers `land`, `change`, `goal` and `milestone`.
- `land` is the stock way, with no gate.
- `change` adds `design` beside `review`. Each gives at most one verdict.
- `goal` and `milestone` add `design` to the goal's own landing into
  `main`, so it reviews the whole goal branch once. The goal's inner
  changes into its branch have no gate, as in the stock.
- The charter skips what `tools/docs check` checks in CI. It judges only
  what the words say:
  - false sentences;
  - new behaviour no area doc states;
  - unrecorded reasons;
  - open records out of step with the code;
  - history, or a growing list.
- The stock charters `implementer.md`, `reviewer.md` and `goal.md` are
  copied verbatim, because a project way reads its charters from the
  repository. They no longer follow the deployment's updates by
  themselves.

## What does not change

- The public contract docs keep their places and roles. They follow the
  same rule and size limit; links to removed documents are fixed.
- `docs/development.md`, `examples/README.md`,
  `tests/benchmark/README.md` and `src/io/uapi/README.md` stay, apart from
  fixes.
- No code changes, apart from comments that cite moved or deleted
  documents and decisions.
- `docs/design/draft/` and the fixed-shapes milestone.

## Risks

- The build job's skip step compares against the pull request's base. A
  stacked pull request into a goal branch compares against that branch,
  which is what it should do.
- Writing the core docs is new writing from about 9,200 lines of C. Each
  core goal re-reads its docs against the code before landing, and reports
  what it corrected.
- A decision record governing files of two I/O areas belongs to one of
  them (layout rule 4). The other files an open record of kind `doc`,
  which `finish-tree` settles.

## Open questions

None.
