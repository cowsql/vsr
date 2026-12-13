## docs-check: The docs check, the CI split and stub docs

The plan is `design-docs-tree.md` in your documents. Read it first,
especially "Layout rules", "Coverage", "Where old content goes", "Record
formats", "The checks" and "CI". Then read `AGENTS.md` and
`docs/design/README.md` in the checkout.

Work:

1. Write `tools/docs` as "The checks" describes:
   - POSIX `sh` using only `git`, `grep`, `sed` and `awk`, clean under
     ShellCheck;
   - `tools/docs check` and `tools/docs which PATH...`.

   Add a `check-docs` target to `Makefile.am` that runs it. Add the script
   to ShellCheck's set in `make lint`. Add `tools/docs`, `AGENTS.md`,
   `CLAUDE.md` and the `docs/design` directory to `EXTRA_DIST`. Automake
   copies a listed directory whole, so `EXTRA_DIST` never has to list
   design files one by one.
2. Create a stub for every area doc in "Coverage":
   - Each has the fixed block, its full `Covers:` line and `Status: not
     yet migrated`.
   - The status line names the old sections that hold the stub's content
     today ("Where old content goes").
   - Core stubs say there is no internal doc yet, and point to the code,
     `DESIGN.md`, `docs/protocol.md` and `docs/vsr-api.md`.
3. Create one open record per test in `XFAIL_TESTS`
   (`dead_backup_apply`, `held_store_deadline`), each with:
   - `Kind: bug`;
   - its `Test:` line;
   - the text of its row in `tests/regression/README.md`, checked against
     the test.
4. Create `docs/design/oversize`, listing `docs/io-design.md` and
   `docs/io-implementation.md`.
5. Leave checks 8 and 9 implemented but off. Goal `decisions` turns on 8,
   and goal `finish-tree` turns on 9.
   - You may exempt, inside the tool, documents that goal `history`
     deletes (`docs/handover/`, `docs/changes.md`,
     `docs/implementation.md`, `tests/fuzzy/KNOWN_FAILURES.md`).
   - Fix any other broken link the check finds.
6. Change `.github/workflows/ci.yml` as "CI" says: a `docs` job, and a
   `build` job that skips its steps when every changed file is Markdown or
   under `docs/`.
7. Update what this goal makes false:
   - `docs/development.md`: its CI paragraph is already false. CI runs one
     Clang build and `make check`, plus the new `docs` job.
     `check-docs` joins its list of checks.
   - `AGENTS.md`: finding a file's doc is now `tools/docs which PATH`.
   - `docs/design/README.md`, where it describes the tool.

Checks:

- `tools/docs check` passes on the result.
- On a scratch copy, the check fails with a line naming each of these
  problems:
  - a new file under `src/` that no doc covers;
  - a file covered twice;
  - a `Covers:` path that does not exist;
  - a broken relative link;
  - a record over 8 KiB;
  - a doc over 40 KiB that is not in `oversize`;
  - an `oversize` entry under its limit;
  - an `open/<slug>` citation with no record;
  - an XFAIL test with no record.

  Show each output in your report.
- `tools/docs which src/io/store.c` prints `docs/design/io/store.md`.
- `make check` passes, and ShellCheck is clean on `tools/docs`.
- Report which jobs ran on this goal's landing. Say whether anything about
  temper's landing makes a docs-only pull request wait for more than the
  two jobs.

## history: Remove the history docs, collect open problems, slim the test docs

After: docs-check

The plan is `design-docs-tree.md` in your documents: "Layout rules",
"Record formats" and the rows of "Where old content goes" for
`implementation.md`, `changes.md`, `handover/`, `KNOWN_FAILURES.md` and the
two test READMEs.

Work:

1. Before deleting anything, move what is still true and useful:
   - `docs/implementation.md` "Engineering priorities": into a short
     "Conventions" section of `AGENTS.md`.
   - Its work sequence, validation obligations, campaigns and coverage of
     the validation matrix: into `docs/design/testing.md` (still a stub
     otherwise), checked against `Makefile.am` and the tests.
   - Open problems, each into its own record under `docs/design/open/`:
     - the handover's "Open items";
     - `docs/io-design.md` section 11's open items;
     - `docs/io-implementation.md` section 11.

     Check each against the code first. Drop what is already closed, and
     say so in your report.
   - The convention of `tests/fuzzy/KNOWN_FAILURES.md`: into
     `docs/design/README.md` "Open problems".
2. Delete `docs/handover/`, `docs/changes.md`, `docs/implementation.md`
   and `tests/fuzzy/KNOWN_FAILURES.md`. Remove any exemption the tool has
   for them.
3. Test docs:
   - Move each row of `tests/regression/README.md` into its test's header
     comment. Merge with what is there; the comment is the record. Keep
     the README's conventions, and add one: an open bug's test is in
     `XFAIL_TESTS` with an open record.
   - In `tests/README.md`, drop the per-test lists. Keep the layers,
     conventions, scheduler profiles and flags.
4. Rewrite every reference to a deleted file, anywhere in the repository
   (`git grep`):
   - `README.md` "Documentation and checks": link the internal design
     tree instead.
   - `tests/README.md`.
   - The three regression tests that cite
     `docs/handover/engine-phase-2.md`: `compare_load_order.c`,
     `dead_backup_apply.c` and `held_store_deadline.c`.
   - `Makefile.am`: the comment that cites `docs/implementation.md`, and
     the deleted files' entries in `EXTRA_DIST`.

Don't edit `docs/io-design.md` or `docs/io-implementation.md`. Goal
`finish-tree` deletes them, and the open items copied out of them stay
there until then.

Checks:

- `tools/docs check` passes.
- `git grep -nE 'handover|changes\.md|[^-]implementation\.md|KNOWN_FAILURES'`
  finds nothing outside `docs/design/draft/`, `docs/io-design.md` and
  `docs/io-implementation.md`.
- `make check` and `make distcheck` pass. Only comments changed in `.c`
  files.
- Your report lists each open record created, and each open item dropped
  as closed with the evidence.

## decisions: Decisions as records named by slug

After: history

The plan is `design-docs-tree.md` in your documents: decision 5, "Layout
rules" 4 and 5, and the decision format in "Record formats".

Work:

1. Convert the 139 decisions of `docs/io-design.md` section 10 into records
   under `docs/design/decisions/<slug>.md`, each in its current form:
   - Read the whole log. Fold into each decision every later one that
     amends it. For example, 52 and 53 replace 5, and 69 amends 36 and 42.
   - A wholly replaced decision gets no record. Its rejected alternatives
     go into its replacement.
   - `Governs:` names the source files it constrains. The first path names
     its owning area ("Coverage").
   - `Formerly:` lists every old number the record absorbs. Each number
     from 1 to 139 appears on exactly one `Formerly:` line.
2. Rewrite every citation of a numbered decision to `decisions/<slug>` form,
   anywhere in the repository (`git grep`), apart from
   `docs/io-design.md`, `docs/io-implementation.md` and
   `docs/design/draft/`. There are 312 today, all `decision N` or
   `decisions N, M and K`. A citation of a replaced decision cites its
   replacement.
3. Turn on check 8 in `tools/docs`.

Don't edit `docs/io-design.md` or `docs/io-implementation.md`. Don't change
code beyond comments.

Checks:

- `tools/docs check` passes with check 8 on.
- `git grep -nE '[Dd]ecisions? [0-9]'` finds nothing outside
  `docs/io-design.md`, `docs/io-implementation.md` and
  `docs/design/draft/`.
- Every number from 1 to 139 appears on exactly one `Formerly:` line
  (script it).
- `make check` passes.
- Your report has a table of each number and its slug.

## core-state: Core design docs for the step loop, ownership, validation and reads

After: docs-check

The plan is `design-docs-tree.md` in your documents: "Layout rules",
"Record formats" and your rows of "Coverage".

Replace the stubs `docs/design/core/overview.md`, `core/validate.md` and
`core/reads.md` with full docs, written from the code. This is new writing:
read every covered file whole.

- Describe what the code does now. Don't repeat the public contract
  (`DESIGN.md`, `docs/protocol.md`, `docs/vsr-api.md`, `include/vsr.h`);
  link it.
- Record a choice as a new decision record only when its reason can be
  established from the code, its comments, the public docs or `git log`.
- Where the code looks wrong, add an open record, not a code fix. Look in
  `docs/design/open/` for an existing record first.
- Don't edit other areas' docs or records, `AGENTS.md`, or code.

Checks:

- `tools/docs check` passes, and none of your three docs is still a stub.
- Before landing, re-read each doc against its covered files sentence by
  sentence. Your report lists what that pass corrected.
- Each doc is under 40 KiB.

## core-replication: Core design docs for replication, view change, recovery and state transfer

After: docs-check

As goal `core-state` says, for `docs/design/core/replication.md`
(`src/protocol.c`, `src/protocol.h`) and `docs/design/core/transition.md`
(`src/transition.c`, `src/transition.h`). The plan is
`design-docs-tree.md` in your documents. Together the two files are about
4,200 lines; read both whole.

Checks: as goal `core-state`.

## core-lifecycle: Core design docs for checkpoints and epochs

After: docs-check

As goal `core-state` says, for `docs/design/core/checkpoint.md`
(`src/checkpoint.c`, `src/checkpoint.h`) and `docs/design/core/epochs.md`
(`src/epochs.c`, `src/epochs.h`). The plan is `design-docs-tree.md` in
your documents.

Checks: as goal `core-state`.

## io-network: I/O design docs for the codec, links and streams

After: decisions

The plan is `design-docs-tree.md` in your documents: "Layout rules",
"Record formats", and your rows of "Coverage" and "Where old content goes".

Replace the stubs `docs/design/io/codec.md`, `io/link.md` and
`io/stream.md` with full docs.

1. Start from the old sections "Where old content goes" names for each.
   Verify every sentence against the covered files:
   - keep what is true, in the present tense;
   - correct what is false;
   - drop history ("an earlier draft..."), plans and anything the
     decision records already hold. Cite the records instead.
2. Decision records whose first `Governs:` path you cover are yours:
   correct them against the code. If a record you don't own is wrong, add
   an open record of `Kind: doc` naming it and the correction.
3. Where the code looks wrong, add an open record, not a code fix.

Don't edit `docs/io-design.md`, `docs/io-implementation.md`, other areas'
docs, or code. Goal `finish-tree` rewrites the code comments that cite the
old documents.

Checks:

- `tools/docs check` passes, and none of your docs is still a stub.
- Every section of the old documents that the table assigns to you is
  accounted for in your report: moved, corrected (and how) or dropped (and
  why).
- Each doc is under 40 KiB.

## io-storage: I/O design docs for the store and snapshots

After: decisions

As goal `io-network` says, for `docs/design/io/store.md`,
`io/store-format.md` and `io/snapshot.md`. The plan is
`design-docs-tree.md` in your documents. `io/store-format.md` covers no
files; `io/store.md` links it.

Checks: as goal `io-network`.

## io-engine: I/O design docs for the overview, engine and io_uring executor

After: decisions

As goal `io-network` says, for `docs/design/io/overview.md`,
`io/engine.md` and `io/uring.md`. The plan is `design-docs-tree.md` in
your documents.

Checks: as goal `io-network`.

## io-sim-client: Design docs for the simulation, the client and the test harnesses

After: decisions

As goal `io-network` says, for `docs/design/sim.md`,
`docs/design/client.md` and `docs/design/testing.md`. The plan is
`design-docs-tree.md` in your documents.

`testing.md` already holds what goal `history` moved there. Complete it:

- the test layers;
- the oracles;
- the harnesses in `tests/lib/` that it covers;
- what each layer proves.

Don't list individual tests; their header comments describe them.

Checks: as goal `io-network`.

## finish-tree: Retire the old I/O documents and close the migration

After: io-network, io-storage, io-engine, io-sim-client, core-state, core-replication, core-lifecycle

The plan is `design-docs-tree.md` in your documents.

Work:

1. Settle every open record of `Kind: doc`:
   - make the correction it names, in the record it names;
   - delete the open record.
2. Rewrite every citation of `docs/io-design.md` or
   `docs/io-implementation.md`, by name or by section, anywhere in the
   repository (`git grep`). Point each to the doc that now holds the
   content ("Where old content goes"). There are about 55 in code.
   Others are in `README.md`, `src/io/uapi/README.md`, `configure.ac` and
   two `Makefile.am` comments.
3. Delete `docs/io-design.md`, `docs/io-implementation.md` and
   `docs/design/oversize`, and remove the two documents from
   `EXTRA_DIST`.
4. Turn on check 9 in `tools/docs`.
5. Update `AGENTS.md` and `docs/design/README.md`:
   - The tree is complete, so remove what they say about the migration and
     the old documents.
   - Keep the note on `docs/design/draft/` until its owner removes it.

Checks:

- `tools/docs check` passes with checks 8 and 9 on and no `oversize` file.
- `git grep -nE 'io-design|io-implementation'` finds nothing outside
  `docs/design/draft/`.
- No open record of `Kind: doc` remains.
- `make check` and `make distcheck` pass.
