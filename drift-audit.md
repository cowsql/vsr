# Audit the design tree against the code

Status: draft, chat 103. Its goals are in `goals.md` beside this file.

## What it is for

The design tree on `main` (`13a9af2`) was written by the migration goals,
from the code and the old documents. `tools/docs check` proves its
structure: coverage, paths, links, citations, records and sizes. No one but
its writers has checked its prose against the code.

This milestone does that check once:

- it corrects what has drifted;
- it adds what is missing;
- it reports what it found.

After it, the design review step (`.temper/charters/design-reviewer.md`,
landing separately from chat 103) keeps the tree current change by change.

## What changes and what doesn't

Changes, as documents only:

- `docs/design/` (not `docs/design/README.md` and not `draft/`);
- the public documents;
- comments in headers and source files.

Doesn't change:

- what the code does, its tests and the build;
- `tools/docs`, `AGENTS.md` and `docs/design/README.md`, which hold the
  conventions;
- `docs/design/draft/`.

A comment-only edit to a source file still runs the full build in CI.
That's expected.

## How each goal audits

Read `AGENTS.md` and `docs/design/README.md` first. Then, for what the goal
owns:

1. **Area docs.** Read each one's covered files whole. Check every
   sentence of the doc against them.
   - Correct what is false.
   - Add what the code does and the doc doesn't say: a behaviour, an
     invariant, a failure and how it is handled, a limit, or a stored or
     wire form. Keep the sections `docs/design/README.md` "Area docs"
     lists.
   - Remove history and plans.
2. **Decision records it owns.** These are the records whose first
   `Governs:` path one of its docs covers. Check the decision as it stands
   against the code.
   - If the record is stale and the code is right, correct the record.
   - If the code looks wrong, keep the decision and add an open record of
     `Kind: bug`.
   - If what it decides no longer exists, delete the record and rewrite
     its citations.
3. **Open records it owns.** These are the records whose first `Affects:`
   path one of its docs covers. Check the problem against the code.
   - If the problem is gone, delete the record. A record whose `Test:`
     test is still in `XFAIL_TESTS` isn't gone, because the test still
     fails: report the mismatch instead.
   - If the record describes the problem wrongly, correct it.
4. **Comments.** Correct header and code comments in its covered files
   that are false. Change wording only.
5. **Code.** Where the code looks wrong, add an open record. Don't fix the
   code.
6. **Outside its ownership.** Where it finds a false sentence in a file
   another goal owns, report it under `Left:`, with the file, the sentence
   and the correction. Don't edit the file. Chat 103 reconciles these
   after the milestone.

## Goals

There are eight goals, all in parallel. Seven own the area docs, split as
the migration split them. One owns the public documents. No two goals edit
the same file, because ownership follows the `Covers:` lines and the first
`Governs:` or `Affects:` path.

## Checks

- `tools/docs check` passes.
- No change touches anything but Markdown and comments.
- The goal's result holds its findings, as its words ask.

## Open questions

1. Should the goals correct what they find, or report it first and
   correct it in a second round? Recommendation: correct as they go, and
   report what they corrected. The corrections are documents only, a
   second round would read everything twice, and the report still shows
   all the drift.
