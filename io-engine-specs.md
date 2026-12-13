# io-engine: specs ready to cut

Goal `io-engine` (task 114) writes `docs/design/io/overview.md`,
`io/engine.md` and `io/uring.md`. It is made of documents, so it has no
design of its own: these specs are the contract. Written 2026-12-13 while
main was still at `1e95706` (stage 0 only), so none of them is cut yet.

## Before cutting (the coordinator)

1. Read main's tip (`read_forge what=branch branch=main`). Check with
   `read_forge what=file` on main that these exist:
   `tools/docs`, `docs/design/io/overview.md` (a stub), at least one record
   in `docs/design/decisions/`. If not, the decisions goal hasn't landed:
   park again.
2. Cut one change with `merge` naming main's tip, its words: "Brings
   docs-check, history and decisions from main (the stubs, tools/docs, the
   decision records) for the three io-engine doc changes."
3. Cut the three specs below in one batch, each with `after` naming the
   merge change. They are independent of each other.
4. Line numbers below are from `1e95706`. No goal before this one edits
   `docs/io-design.md` or `docs/io-implementation.md`, so they still hold.
   Check them with a grep of the section headings anyway.

## Shared rules for all three (repeated in each spec)

- Plan: `design-docs-tree.md` in the documents, "Layout rules", "Record
  formats", "Coverage", "Where old content goes". Also
  `docs/design/README.md` and `AGENTS.md` in the checkout.
- Keep the stub's fixed block (title, `Covers:`, `Contract:`, `Tests:`),
  drop `Status: not yet migrated`, then the sections: purpose; numbered
  invariants; how it works; edges; failure handling; tests that prove it;
  known limits citing `open/` records.
- Verify every sentence of the old sections against the covered files: keep
  what is true (present tense), correct what is false, drop history, plans
  and what decision records hold (cite `decisions/<slug>` instead).
- Decision records whose first `Governs:` path is a covered file belong to
  this change: correct them against the code. A wrong record owned
  elsewhere gets a new `docs/design/open/<slug>.md` with `Kind: doc`
  naming it and the correction. Code that looks wrong gets an open record
  (`bug` or `gap`), never a code fix. Look in `docs/design/open/` first.
- Don't edit `docs/io-design.md`, `docs/io-implementation.md`, other
  areas' docs, or code.
- Boundaries between the three docs: `io/overview.md` holds the
  architecture, the executor seam in outline, the ownership and memory
  models and the source layout. `io/engine.md` holds the engine,
  loop, replica, pool, slots and deadlines. `io/uring.md` holds the
  platform baseline, the io_uring executor and the executor contract.
  Each links the others rather than repeating them.

---

## Spec 1

I/O overview design doc

## Goal

Replace the stub `docs/design/io/overview.md` (covers `include/vsr-io.h`)
with the full area doc: what the I/O layer is, its architecture, its
ownership and memory models and its source layout, verified against the
code.

Acceptance:
- `tools/docs check` passes, and `io/overview.md` is no longer a stub.
- The doc is under 40 KiB.
- The report accounts for every old section assigned to this doc (listed
  under Inputs): moved, corrected (and how) or dropped (and why).
- Records owned by this doc (first `Governs:` path `include/vsr-io.h`)
  are checked against the code, and corrected where wrong.

## Inputs

- Plan: `design-docs-tree.md` in the documents ("Layout rules", "Record
  formats", "Coverage", "Where old content goes"); `docs/design/README.md`;
  `AGENTS.md`.
- Old sections: `docs/io-design.md` 1 Purpose and scope, 3 Architecture
  (the executor seam, a loop-less library, three loop forms, engines and
  threads, multi-group scope), 4 Ownership model (with "One PREPARE
  through the mechanics", "Receive path", "Send path");
  `docs/io-implementation.md` 1 Source layout and dependency order, 2
  Memory model.
- Code: `include/vsr-io.h` whole; the `src/io/` files the old text
  describes, as needed to verify it.
- `tools/docs which include/vsr-io.h` lists the records that govern it.

## Scope

- Writes `docs/design/io/overview.md`, owned decision records, new
  `docs/design/open/*.md`.
- Excluded: `docs/io-design.md`, `docs/io-implementation.md`, other
  area docs (`io/engine.md` and `io/uring.md` are written by sibling
  changes at the same time), code.
- The executor seam: give the outline here and link `uring.md` for the
  contract. If the old text needs more than outline, keep it here and say
  so.
- If the doc would pass 40 KiB, move the source layout into a second doc
  only after asking.

## Steps

Follow the shared rules above (copy them into the spec when cutting).

## Report

The section-by-section account; records corrected; open records added;
the doc's size.

---

## Spec 2

I/O engine design doc

## Goal

Replace the stub `docs/design/io/engine.md` with the full area doc for the
engine, loop, replica, pool, slots and deadlines, verified against the
code.

Acceptance: as Spec 1, for `io/engine.md` and its covered files
`src/io/engine.c`, `src/io/engine.h`, `src/io/loop.c`, `src/io/replica.c`,
`src/io/pool.c`, `src/io/pool.h`, `src/io/slots.c`, `src/io/slots.h`,
`src/io/deadline.c`, `src/io/deadline.h`.

## Inputs

- Plan and guide as Spec 1.
- Old sections: `docs/io-design.md` 7 Application boundary except "Joint
  snapshot ops" (no vtables, wrappers, reads are local, local submission,
  helpers); `docs/io-implementation.md` 3 Pool, Slots, Deadlines, Engine;
  7 Engine internals (7.1 to 7.8: poll, submit, op routing, prepare,
  complete, leases, replica attach/start/stop/detach, STATUS and stats).
- Code: the covered files whole.

## Scope

- Writes `docs/design/io/engine.md`, owned decision records, new open
  records.
- Excluded: as Spec 1. "Joint snapshot ops" belongs to `io/snapshot.md`
  (another goal): link it, don't write it.

## Steps

As Spec 1.

## Report

As Spec 1.

---

## Spec 3

io_uring executor design doc

## Goal

Replace the stub `docs/design/io/uring.md` with the full area doc for the
platform baseline, the io_uring executor and the executor contract,
verified against the code.

Acceptance: as Spec 1, for `io/uring.md` and its covered files
`src/io/uring.c`, `src/io/uring.h`, `src/io/uapi/io_uring.h`,
`src/io/uapi/io_uring/zcrx.h`, `src/io/uapi/README.md`.

## Inputs

- Plan and guide as Spec 1.
- Old sections: `docs/io-design.md` 2 Platform baseline;
  `docs/io-implementation.md` 3 Executor: io_uring; 8 Executor contract.
- Code: `src/io/uring.c`, `src/io/uring.h` whole; the uapi headers by
  search (they are vendored kernel headers: describe what is vendored and
  why, from `src/io/uapi/README.md`, not their contents).
- The platform baseline decision is the replacement of old decisions 5,
  52 and 53: cite its record; the baseline "kernel 7.2, liburing 2.15" is
  replaced.

## Scope

- Writes `docs/design/io/uring.md`, owned decision records, new open
  records.
- Excluded: as Spec 1. `src/io/uapi/README.md` may get fixes only (plan,
  "What does not change"); its citations of the old docs belong to goal
  `finish-tree`.

## Steps

As Spec 1.

## Report

As Spec 1.
