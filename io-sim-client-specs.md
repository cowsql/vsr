# io-sim-client: the plan and its draft specs

Goal io-sim-client (task 115) writes `docs/design/sim.md`,
`docs/design/client.md` and `docs/design/testing.md`. Its request is made of
documents, so it has no design of its own: the request, `design-docs-tree.md`
and the specs below are the contract.

## Why nothing is cut yet

The goal started on 2026-12-13 while main was still at `1e95706` (stage 0).
Its request says "After: decisions", and its checks need what the goals
before it make:

- `tools/docs` (goal docs-check, task 106);
- the stubs `docs/design/sim.md`, `client.md`, `testing.md` (docs-check);
- the content history (task 107) moves into `testing.md`, and the slimmed
  `tests/README.md`;
- the decision records under `docs/design/decisions/` (goal decisions,
  task 108).

So the goal holds until decisions lands on main.

## When decisions has landed on main

1. Read main's tip (`read_forge what=branch`). Check it holds
   `tools/docs`, the three stubs, `docs/design/decisions/` and history's
   content in `docs/design/testing.md`. If not, hold again.
2. Start the catch-up: `start` with `merge` = main's tip, words "Bring main
   into the goal branch: tools/docs, the stubs, history's testing content
   and the decision records, for the three docs changes." Name it
   `catch-up`.
3. In the same batch, cut the three changes below, each `after:
   ["catch-up"]`. Before cutting, check each cited name exists on main's
   tip (stub paths, `tools/docs`, `tests/lib/*`); fix the spec if not.
4. If `start` refuses the merge (no merge job), ask the requester to have
   main merged into the goal branch.

The three changes touch disjoint files, apart from possible new open
records (an add/add on one slug is settled by renaming).

## Change: sim.md

Title: Write the simulation design doc

```text
## Goal
Replace the stub `docs/design/sim.md` with the full design doc of the
deterministic simulation, as goal io-network says in `goals.md` (in the
goal's documents) for its docs. Acceptance:
- `tools/docs check` passes and `sim.md` is no longer a stub;
- `sim.md` is under 40 KiB, has the fixed block of "Record formats" in
  `design-docs-tree.md` (Covers, Contract, Tests) and its sections;
- every sentence is true of `include/vsr-sim.h` and `src/sim/*` on this
  branch, present tense, no history or plans;
- your report accounts for each old section assigned to sim.md: moved,
  corrected (how) or dropped (why).

## Inputs
- `design-docs-tree.md`: "Layout rules", "Record formats", "Coverage",
  "Where old content goes" (rows for `sim.md`).
- `goals.md`: io-network's work items 1 to 3 (they apply to this doc).
- Old content: `docs/io-design.md` section 9 "Simulation and testing" (the
  simulation's part: world, clock, network and disk fault models, crash
  and restart, ownership enforcement, why it is a public library);
  `docs/io-implementation.md` section 3 "Simulation".
- Code: `include/vsr-sim.h`, `src/sim/sim.h`, `world.c`, `net.c`,
  `disk.c`, `exec.c`. Read them whole.
- Decision records under `docs/design/decisions/` whose `Governs:` names a
  file under `src/sim/` or `include/vsr-sim.h`.

## Scope
- Yours: `docs/design/sim.md`; decision records whose first `Governs:`
  path is a file sim.md covers (correct them against the code).
- Excluded: `docs/design/testing.md` and `docs/design/client.md` (sibling
  changes write them); other areas' docs; `docs/io-design.md`,
  `docs/io-implementation.md`; code, including comments.
- io-design 9's testing part (layers, oracles, conformance suite, wrapper
  executor) goes to testing.md, not here; link testing.md for it.
- A wrong record you don't own: add `docs/design/open/<slug>.md`, `Kind:
  doc`, naming it and the correction. Code that looks wrong: an open record
  of kind bug or gap, never a fix. Look in `docs/design/open/` first.
- Cite decisions as `decisions/<slug>`, never by number.

## Steps
Write sim.md from the old sections, checking each sentence against the
code. Number its invariants so tests and comments can cite them. Its
"edges" section names the executor seam (`vsr_io_executor_ops`, the I/O
area docs under `docs/design/io/`) and the harnesses testing.md covers.

## Report
The old-section accounting; each record corrected and how; each open
record added; anything in the code that contradicts the public contract.
```

## Change: client.md

Title: Write the client design doc

```text
## Goal
Replace the stub `docs/design/client.md` with the full design doc of the
client bookkeeping, as goal io-network says in `goals.md` (in the goal's
documents) for its docs. Acceptance:
- `tools/docs check` passes and `client.md` is no longer a stub;
- under 40 KiB, with the fixed block and sections of "Record formats" in
  `design-docs-tree.md`;
- every sentence true of `include/vsr-client.h` and
  `src/client/client.c` on this branch, present tense, no history or
  plans;
- your report accounts for each old section assigned to client.md.

## Inputs
- `design-docs-tree.md`: "Layout rules", "Record formats", "Coverage",
  "Where old content goes" (rows for `client.md`).
- `goals.md`: io-network's work items 1 to 3.
- Old content: `docs/io-design.md` section 8 "Client" (all its
  subsections); `docs/io-implementation.md` section 3 "Client".
- Code: `include/vsr-client.h`, `src/client/client.c`. Read them whole.
  The public contract it links rather than repeats: `include/vsr-client.h`,
  `docs/vsr-api.md`, `docs/protocol.md`.
- Decision records whose `Governs:` names either file.

## Scope
- Yours: `docs/design/client.md`; decision records whose first `Governs:`
  path is a file client.md covers.
- Excluded: `docs/design/sim.md`, `docs/design/testing.md` (sibling
  changes); other areas' docs; the two old I/O documents; code.
- A wrong record you don't own: an open record of `Kind: doc`. Code that
  looks wrong: an open record, never a fix.
- Cite decisions as `decisions/<slug>`.

## Steps
Write client.md from the old sections, checking each sentence against the
code; number its invariants. Its "edges" section names the core's client
table (`docs/design/core/`), the engine's local submission
(`docs/design/io/engine.md`) and the simulation's use in tests.

## Report
The old-section accounting; records corrected; open records added.
```

## Change: testing.md

Title: Write the testing design doc

```text
## Goal
Complete `docs/design/testing.md`, which already holds what goal history
moved there, into the full design doc of the test layers and harnesses.
Acceptance:
- `tools/docs check` passes and `testing.md` is no longer a stub;
- under 40 KiB, with the fixed block and sections of "Record formats" in
  `design-docs-tree.md`; `Covers:` lists every file in `tests/lib/`;
- it describes: the test layers (unit, integration, regression, fuzzy
  scheduler and libFuzzer, io-level seeded clusters, benchmark); the
  oracles each layer checks; each harness in `tests/lib/`; and what each
  layer proves and what it doesn't;
- it lists no individual tests: their header comments describe them;
- every sentence is true of `tests/lib/*`, `Makefile.am` and the tests on
  this branch; history's content is checked again and kept, corrected or
  dropped;
- each per-test row of `docs/io-implementation.md` section 9 is carried
  into its test's header comment where the comment doesn't already say
  it (comments only);
- your report accounts for each old section assigned to testing.md.

## Inputs
- `design-docs-tree.md`: "Layout rules", "Record formats", "Coverage",
  "Where old content goes" (rows for `testing.md` and
  `tests/README.md`).
- `goals.md`: io-network's work items 1 to 3; io-sim-client's list.
- Old content: `docs/io-design.md` section 9 (its testing part: the
  in-memory host, the seeded scheduler, the io-level layer, the executor
  conformance suite, the fault-injecting wrapper);
  `docs/io-implementation.md` section 9 "Testing plan".
- Code: every file in `tests/lib/` (`check.h`, `faulty_executor`,
  `io_world`, `memory`, `memory_cluster`, `pure_executor`, `random`);
  `Makefile.am` (layers, `XFAIL_TESTS`, the check targets);
  `tests/README.md` (layers, conventions, scheduler profiles and flags).
- Decision records whose `Governs:` names a file in `tests/lib/`.

## Scope
- Yours: `docs/design/testing.md`; decision records whose first
  `Governs:` path is in `tests/lib/`; header comments of test files.
- `tests/README.md` keeps how to run the tests, the conventions and the
  profile flags. testing.md links it and doesn't repeat it. If the two
  disagree, fix the false one.
- Excluded: `docs/design/sim.md` and `client.md` (sibling changes): link
  them for the simulation and the client; other areas' docs; the two old
  I/O documents; code beyond test header comments.
- A wrong record you don't own: an open record of `Kind: doc`. Code that
  looks wrong: an open record, never a fix.
- Cite decisions as `decisions/<slug>`.

## Steps
Number its invariants and oracles so tests can cite them. Its "edges"
section names sim.md (the world the io-level harness runs on), the I/O
area docs and the core docs.

## Report
The old-section accounting; header comments changed; records corrected;
open records added.
```
