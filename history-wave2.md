# history: the part that waits for docs-check

Goal `history` (task 107). Written 2026-12-13 by its designer, for the
coordinator. Cut this once goal `docs-check` has landed on main.

## When docs-check lands

1. Read main's tip (`read_forge what=branch`) and check that it holds
   `tools/docs` and `docs/design/testing.md`.
2. Start a catch-up: `start` recipe `change`, `merge` = main's tip, `name`
   `catch-up`, words: "Bring goal docs-check's tools/docs, design stubs and
   XFAIL open records from main into this goal's branch, for change 'Move
   notes, delete history'."
3. Start the change below with `after: ["catch-up", 117]` (117 cleans
   `tests/`, which this change's `git grep` check covers).

Before cutting, check that the names below still hold on g after the
catch-up: the exemption in `tools/docs` (search `handover`), the
`docs/design/testing.md` stub, AGENTS.md's "Where current design lives".
Amend the spec where docs-check worded them differently.

## The spec

```text
Move notes, delete history

## Goal

Move what is still true out of the history documents, then delete them and
every reference to them. This carries out the rows of "Where old content
goes" for implementation.md, changes.md, handover/ and KNOWN_FAILURES.md in
the plan `design-docs-tree.md` (your documents).

Acceptance:

- `AGENTS.md` gains a short "Conventions" section holding what is still
  true of `docs/implementation.md` "Engineering priorities", and not said
  elsewhere in `AGENTS.md`. `AGENTS.md` stays under 16 KiB.
- `AGENTS.md` "Documents" no longer lists the history documents
  (`docs/handover/`, `docs/changes.md`, `docs/implementation.md`); the rule
  that history stays out of the repository stays. Its paragraph on where
  open problems are spread says instead that open problems are records
  under `docs/design/open/`; section 11 of each old I/O document still
  holds the items those records were copied from, until those documents go.
- `docs/design/testing.md` (a stub made by goal docs-check) gains the work
  sequence, validation obligations, campaigns and coverage of the
  validation matrix from `docs/implementation.md`, in the present tense,
  only where still true: check each claim against `Makefile.am`
  (`TESTS`, `XFAIL_TESTS`, the `cluster` and `cluster_extended` flags, the
  campaign targets) and the tests. Drop "Current status" and "Remaining
  optional work" except what is a still-open gap, which becomes a record
  under `docs/design/open/` (slug starting `test-`). Keep the stub's fixed
  block and its `Status: not yet migrated` line, which still names
  io-design section 9 and io-implementation section 9 for the rest.
- `docs/design/README.md` "Open problems" gains the convention of
  `tests/fuzzy/KNOWN_FAILURES.md`: a failure the seeded scheduler finds
  that no regression test fixes yet gets an open record naming the
  mechanism, the observed effect and one replay command; only defects
  inside the documented failure model qualify (every member available and
  fairly scheduled once faults cease, yet a safety oracle fails or the
  group never converges); impossible liveness demands belong in targeted
  tests. A record with no failing test has no `Test:` line.
- Deleted: `docs/handover/` (all of it), `docs/changes.md`,
  `docs/implementation.md`, `tests/fuzzy/KNOWN_FAILURES.md`.
- `tools/docs` has no exemption left for those paths.
- `Makefile.am`: the comment above `tests_fuzzy_cluster_extended_SOURCES`
  cites `docs/design/testing.md` for the campaigns; `EXTRA_DIST` no longer
  lists the deleted files.
- `README.md` "Documentation and checks": the links to
  `docs/implementation.md` and `docs/changes.md` are replaced by a link to
  the internal design tree, `docs/design/README.md`.
- `git grep -nE 'handover|changes\.md|[^-]implementation\.md|KNOWN_FAILURES'`
  finds nothing outside `docs/design/draft/`, `docs/io-design.md` and
  `docs/io-implementation.md`.
- `tools/docs check` passes; `make distcheck` passes.

## Inputs

- `docs/implementation.md` (all of it), `tests/fuzzy/KNOWN_FAILURES.md`.
- `AGENTS.md` "Documents"; `docs/design/README.md` "Open problems";
  `docs/design/testing.md`.
- `tools/docs` (its exemption of the history documents), `Makefile.am`
  (`EXTRA_DIST`, the `cluster_extended` comment, `XFAIL_TESTS`).
- `README.md` "Documentation and checks".
- `tests/README.md` "Seeded cluster scheduler" for the flags the campaigns
  use.

## Scope

- Excluded: `docs/io-design.md` and `docs/io-implementation.md` (goal
  finish-tree deletes them); `docs/design/draft/`; existing records under
  `docs/design/open/` (sibling changes made them); `tests/README.md` and
  `tests/regression/` (a sibling change already rewrote them; if the grep
  still finds something there, fix it and say so).
- If a sentence of "Engineering priorities" is already in `AGENTS.md` or
  `DESIGN.md`, don't repeat it.
- If a claim of `docs/implementation.md` can't be checked from the
  checkout, leave it out of `testing.md` and list it in your report.

## Steps

Move first, then delete, in one change. Nothing else crosses this change's
boundary.

## Report

- What went into `AGENTS.md` "Conventions" and `testing.md`, and what was
  dropped as no longer true, with the evidence.
- Any open record you created.
- The `git grep` output (empty) and `tools/docs check` result.
```
