# Internal design

This tree describes the code on `main` for the people and agents who change
it.

- The public contract stays where users look for it: `README.md`,
  `DESIGN.md`, `include/*.h`, `docs/protocol.md` and `docs/vsr-api.md`.
  This tree links to it and does not repeat it.
- [AGENTS.md](../../AGENTS.md) says how to work with these documents.

The tree is being built. Most area docs are still stubs (see "Stubs"
below), and `AGENTS.md` says which older documents hold their design today.

## Layout

| Path | Holds |
| --- | --- |
| `core/` | the core: `src/*.c`, `include/vsr.h` |
| `io/` | the I/O layer: `src/io/`, `include/vsr-io.h` |
| `client.md` | the client: `src/client/`, `include/vsr-client.h` |
| `sim.md` | the simulation: `src/sim/`, `include/vsr-sim.h` |
| `testing.md` | the test layers, their oracles, and the harnesses in `tests/lib/` |
| `decisions/` | one file per decision |
| `open/` | one file per open problem |

Each file under `src/`, `include/` and `tests/lib/` is covered by exactly
one area doc.

No index is kept by hand. Each file says what it covers, governs or
affects. Parallel changes therefore add files instead of editing one shared
list. The only conflicts left are two changes to one area doc, which are
settled like two changes to one source file.

## Area docs

An area doc opens with a fixed block:

```text
# Store

Covers: `src/io/store.c`, `src/io/store.h`
Contract: `include/vsr-io.h`; docs/vsr-api.md "Indexed storage"
Tests: `tests/integration/uring_faults.c`, `tests/fuzzy/recovery.c`
```

- `Covers:` lists the files whose design this doc holds.
- `Contract:` points to the public contract for those files.
- `Tests:` names the tests that prove the design.

Then it has these sections:

- its purpose;
- its invariants, numbered so that tests and comments can cite them;
- how it works;
- its edges with neighbouring areas;
- failure handling;
- the tests that prove it;
- known limits, citing open records.

An area doc is written in the present tense, with no history and no plans.

A doc may cover no files when another doc of its area links to it. One
example is a store's on-disk format, linked from the store's doc. Its
`Covers:` line then quotes no path.

### Stubs

A stub has the fixed block and, in place of the sections, a paragraph that
starts `Status: not yet migrated` and names the sections of older
documents that hold the area's design today. Writing the design replaces
the paragraph.

## Decisions

There is one file per decision, `decisions/<slug>.md`:

```text
# The decision, in one line

Governs: `src/io/store.c`

The decision as it stands now.

Why: the reasons.

Rejected: the alternatives, and why each lost.
```

- The slug is 3 to 48 lowercase letters, digits and hyphens, and names the
  subject. Code and documents cite the decision as `decisions/<slug>`.
- `Governs:` names the files the decision constrains. The area doc that
  covers the first of them owns the record. Only a change to that area
  edits it.
- A decision is kept in its current form. A change that amends it edits
  the record.
- A change that replaces it deletes the record, moves what was rejected
  into the replacement, and rewrites every citation.
- A record converted from the numbered log in `docs/io-design.md` has a
  `Formerly:` line listing the old numbers it absorbs.

## Open problems

There is one file per known open problem, `open/<slug>.md`:

```text
# What is wrong, in one line

Kind: bug
Affects: `src/protocol.c`
Test: `tests/regression/dead_backup_apply`

How it shows, why it happens, and what would close it.
```

- `Kind` is one of these:
  - `bug`: the code is wrong.
  - `gap`: something is missing.
  - `question`: a choice not yet made.
  - `deferred`: a plan put off. Its `Plan:` line names the temper task
    whose documents hold the plan.
  - `doc`: a document outside the finder's area is wrong.
- `Test:` names a test in `XFAIL_TESTS` in `Makefile.am` that reproduces
  the bug. Each test in `XFAIL_TESTS` has exactly one open record. A
  record with no failing test has no `Test:` line.
- The change that closes a problem deletes its record. If the problem is a
  bug, the change also takes its test out of `XFAIL_TESTS`.

A failure that the seeded scheduler (`tests/fuzzy/cluster`) finds and that
no regression test fixes yet gets an open record. The record names the
mechanism, the observed effect and one replay command, run from a build
directory (`trace` in place of `quiet` prints the action trace). Only
defects inside the documented failure model qualify: every member is
available and fairly scheduled once faults cease, yet a safety oracle fails
or the group never converges. An impossible liveness demand, such as more
than `f` members lost or a group without fault tolerance losing state,
belongs in a targeted test, not in a record.

## Limits

Every Markdown file in the repository has a size limit, so that an agent
can read it whole:

| Files | Limit |
| --- | --- |
| records in `decisions/` and `open/` | 8 KiB |
| `AGENTS.md` | 16 KiB |
| any other Markdown file | 40 KiB |

A document that would pass its limit splits. A list that would grow with
the code becomes a directory of records.

`oversize` lists the files still over their limit, one repository path per
line and nothing else. An entry must be a tracked Markdown file that is
still over its limit, so the list only shrinks. The checks skip the files
it lists, except the size check.

## Field lines

A field is one line that starts with its name: `Covers:`, `Contract:`,
`Tests:`, `Governs:`, `Affects:`, `Kind:`, `Test:`, `Plan:` or `Status:`.
The paths on a `Covers:`, `Governs:`, `Affects:`, `Tests:` or `Test:` line
are the backtick-quoted tokens on that one line; nothing else on it is a
path. A path names one file, never a directory, so a new file is covered
only once a doc lists it.

## The tool

`tools/docs` works from any directory in the work tree. It has two
commands:

- `tools/docs which PATH...` prints, for each repository path, the area
  doc that covers it, then the decisions whose `Governs:` names it, then
  the open records whose `Affects:` names it. With more than one path, a
  line `PATH:` heads each group.
- `tools/docs check` prints one line per problem, starting with the path
  it concerns, and exits 1 if there is any. `make check-docs` runs it, and
  so does CI on every pull request. It checks that:
  1. each tracked file under `src/`, `include/` and `tests/lib/` is covered
     by exactly one area doc;
  2. each path on a `Covers:`, `Governs:`, `Affects:` or `Tests:` line is
     a tracked file;
  3. each relative link in a Markdown file points to a tracked file;
  4. each `decisions/<slug>` or `open/<slug>` citation has its record;
  5. each test in `XFAIL_TESTS` has exactly one open record, and each
     record's `Test:` is in `XFAIL_TESTS`;
  6. each Markdown file is within its limit or listed in `oversize`;
  7. each area doc, decision and open record has its title and required
     lines, and each record's file name is a slug;
  8. no file cites a decision by number, as the numbered log in
     `docs/io-design.md` did; only `docs/io-design.md` and
     `docs/io-implementation.md` still may.

The check skips `draft/`. One more check is written but off: one for stubs
left.
