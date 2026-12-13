# io-storage: the specs to cut once `decisions` lands

Written 2026-12-13 by the designer of goal io-storage (task 113). This goal
writes documents only, so it has no design of its own: these specs are the
contract. They wait because main (1e95706) has none of what they build on:
the area stubs and `tools/docs` (goal `docs-check`), and the decision
records (goal `decisions`).

## How to start them

1. Once `decisions` has landed on main, read main's tip
   (`read_forge what=branch`) and check `docs/design/io/store.md`,
   `docs/design/decisions/` and `tools/docs` exist there.
2. `start` a merge of main's tip into the goal (its words: brings the stubs,
   `tools/docs` and the decision records for the three changes below).
3. Cut the three changes below in one `delegate`/`start` call, each with
   `after` naming that merge. They run in parallel.

Each spec's text is between its two `----` lines.

## Change A: store.md

----
Write the store design doc

## Goal

Replace the stub `docs/design/io/store.md` with a full area doc for
`src/io/store.c` and `src/io/store.h`, verified sentence by sentence
against those files.

Acceptance:

- `tools/docs check` passes; `store.md` has no `Status: not yet migrated`
  line; it is under 40 KiB.
- It has the fixed block and sections of docs/design/README.md "Area docs"
  (purpose, numbered invariants, how it works, edges, failure handling,
  tests, known limits citing `open/` records), in the present tense, with
  no history and no plans.
- It links `store-format.md` for the on-disk format and recovery, and holds
  neither itself.
- Every old section below is accounted for in your report: moved,
  corrected (and how) or dropped (and why).

## Inputs

- `design-docs-tree.md` in the goal's documents: "Layout rules", "Record
  formats", "Coverage", "Where old content goes".
- `AGENTS.md`; `docs/design/README.md`.
- Old sections, the starting text: `docs/io-design.md` section 6's opening
  text, and its "Write path", "Replicated mode", "Indexes" and "Tunables";
  `docs/io-implementation.md` section 3 "Store (`src/io/store.h`)" and 6.1
  "Tail ring and extents", 6.2 "Write pipeline", 6.3 "Indexes".
- Code: `src/io/store.c`, `src/io/store.h`; the contract in
  `include/vsr-io.h` and `docs/vsr-api.md`.
- Decision records under `docs/design/decisions/` whose `Governs:` names a
  store file.

## Scope

- Keep what is true, correct what is false, drop history, plans and what a
  decision record already holds: cite the record (`decisions/<slug>`).
- Decision records whose first `Governs:` path is `src/io/store.c` or
  `src/io/store.h` are this area's. Correct them against the code, except
  records about the on-disk format, recovery or freeing: a sibling change
  writing `store-format.md` corrects those. If one of those is wrong, say
  so under `## Left` with the correction.
- A wrong record of another area: add an open record of `Kind: doc` naming
  it and the correction.
- Where the code looks wrong: an open record (`Kind: bug` or `gap`), not a
  fix. Look in `docs/design/open/` for an existing one first.
- Excluded: `docs/design/io/store-format.md` and `io/snapshot.md` (sibling
  changes write them), other areas' docs, `docs/io-design.md`,
  `docs/io-implementation.md`, `AGENTS.md`, and all code, comments
  included.

## Steps

- Link the format doc as `store-format.md`; its sections are named in that
  change's spec ("Superblock", "Segment header", "Record", "Clients file",
  "Recovery", "Freeing").

## Report

- The account of each old section.
- Each decision record corrected, and how; each open record added.
- What the sentence-by-sentence pass corrected.
----

## Change B: store-format.md

----
Write the store format doc

## Goal

Replace the stub `docs/design/io/store-format.md` with a full doc of the
store's on-disk format, recovery and freeing, verified against the code
that writes and reads them. It covers no files; `io/store.md` links it.

Acceptance:

- `tools/docs check` passes; `store-format.md` has no `Status: not yet
  migrated` line; it is under 40 KiB.
- It keeps the stub's fixed block (its `Covers:` form as the stub and the
  tool have it) and the sections of docs/design/README.md "Area docs" that
  apply, in the present tense, with no history and no plans.
- It has sections headed "Superblock", "Segment header", "Record",
  "Clients file", "Recovery" and "Freeing" (others as you need).
- Every byte layout, size and field it states matches the structs and
  encoders in the code.
- Every old section below is accounted for in your report: moved,
  corrected (and how) or dropped (and why).

## Inputs

- `design-docs-tree.md` in the goal's documents: "Layout rules", "Record
  formats", "Coverage", "Where old content goes".
- `AGENTS.md`; `docs/design/README.md`.
- Old sections, the starting text: `docs/io-design.md` section 6 "Records
  and recovery"; `docs/io-implementation.md` section 5 "Store format" (5.1
  to 5.4) and 6.4 "Recovery", 6.5 "Freeing".
- Code: `src/io/store.c`, `src/io/store.h`; the wire structs and encoders
  in `src/io/wire.h` and `src/io/codec.c` (`vsr_io_wire_superblock`,
  `vsr_io_wire_segment`, `vsr_io_wire_record`, the clients-file name and
  records); the clients file's writer and reader in `src/io/snapshot.c`.

## Scope

- Keep what is true, correct what is false, drop history, plans and what a
  decision record already holds: cite the record (`decisions/<slug>`).
- Decision records whose first `Governs:` path is `src/io/store.c` or
  `src/io/store.h` and whose subject is the on-disk format, recovery or
  freeing are yours to correct; the sibling change writing `store.md`
  corrects the rest. If one of the rest is wrong, say so under `## Left`
  with the correction.
- A wrong record of another area (codec, snapshot): add an open record of
  `Kind: doc` naming it and the correction.
- Where the code looks wrong: an open record (`Kind: bug` or `gap`), not a
  fix. Look in `docs/design/open/` for an existing one first.
- Excluded: `docs/design/io/store.md`, `io/snapshot.md` and `io/codec.md`
  (sibling changes and goals write them), `docs/io-design.md`,
  `docs/io-implementation.md`, `AGENTS.md`, and all code, comments
  included.

## Steps

- The six section names above: `store.md` and `snapshot.md` link this
  file and name them.

## Report

- The account of each old section.
- Each decision record corrected, and how; each open record added.
- What the sentence-by-sentence pass corrected.
----

## Change C: snapshot.md

----
Write the snapshot design doc

## Goal

Replace the stub `docs/design/io/snapshot.md` with a full area doc for
`src/io/snapshot.c` and `src/io/snapshot.h`, verified sentence by sentence
against those files.

Acceptance:

- `tools/docs check` passes; `snapshot.md` has no `Status: not yet
  migrated` line; it is under 40 KiB.
- It has the fixed block and sections of docs/design/README.md "Area docs"
  (purpose, numbered invariants, how it works, edges, failure handling,
  tests, known limits citing `open/` records), in the present tense, with
  no history and no plans.
- The clients file's byte layout is in `store-format.md` "Clients file":
  link it, don't repeat it.
- Every old section below is accounted for in your report: moved,
  corrected (and how) or dropped (and why).

## Inputs

- `design-docs-tree.md` in the goal's documents: "Layout rules", "Record
  formats", "Coverage", "Where old content goes".
- `AGENTS.md`; `docs/design/README.md`.
- Old sections, the starting text: `docs/io-design.md` section 7 "Joint
  snapshot ops"; `docs/io-implementation.md` section 3 "Snapshots
  (`src/io/snapshot.h`)".
- Code: `src/io/snapshot.c`, `src/io/snapshot.h`; the contract in
  `include/vsr-io.h` and `docs/vsr-api.md`.

## Scope

- Keep what is true, correct what is false, drop history, plans and what a
  decision record already holds: cite the record (`decisions/<slug>`).
- Decision records whose first `Governs:` path is `src/io/snapshot.c` or
  `src/io/snapshot.h` are this area's: correct them against the code.
- A wrong record of another area: add an open record of `Kind: doc` naming
  it and the correction.
- Where the code looks wrong: an open record (`Kind: bug` or `gap`), not a
  fix. Look in `docs/design/open/` for an existing one first.
- Excluded: `docs/design/io/store.md` and `io/store-format.md` (sibling
  changes write them), other areas' docs, `docs/io-design.md`,
  `docs/io-implementation.md`, `AGENTS.md`, and all code, comments
  included.

## Steps

- Link the clients file's layout as `store-format.md`, section "Clients
  file".

## Report

- The account of each old section.
- Each decision record corrected, and how; each open record added.
- What the sentence-by-sentence pass corrected.
----
