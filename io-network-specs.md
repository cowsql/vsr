# io-network: the changes to cut

Written by the designer on 2026-12-13. The goal writes documents only, so it
has no design of its own: these specs and the plan (`design-docs-tree.md`)
are the contract.

Cut all four in one `start` batch, once goal `decisions` has landed on main
(main then holds `tools/docs`, the stubs, `docs/design/open/` and
`docs/design/decisions/`). On 2026-12-13 main was still `1e95706`, with none
of them.

1. A merge entry: `name: "catch-up"`, `merge:` main's tip read with
   `read_forge what=branch`, words below.
2. The three doc changes, each with `after: ["catch-up"]`, words below.

## Merge words

```text
Bring main's design tree into the goal

Takes main into the goal's branch for the codec, link and stream doc
changes. It brings what goals docs-check, history and decisions landed:
tools/docs and its check-docs target, the area-doc stubs under docs/design/,
the open records in docs/design/open/ and the decision records in
docs/design/decisions/, with code comments citing decisions/<slug>.
```

## Shared by the three doc specs

Each spec below repeats what it needs; this list is for the coordinator.

- Boundary: `io/codec.md` holds every byte layout on the wire (frame,
  HELLO, MESSAGE, stream frames). `io/link.md` and `io/stream.md` link to it
  for bytes and describe behaviour only.
- Each change edits only its own doc, the decision records it owns, and new
  open records. Open records are new files, so the three don't conflict;
  if a merge shows two new records with one slug, the later renames its own.

## Spec: codec

```text
Codec design doc

## Goal

Replace the stub docs/design/io/codec.md with the full design doc of the
codec, the cursor and CRC32C, built from the old sections and verified
sentence by sentence against the covered files.

Acceptance:
- docs/design/io/codec.md has the fixed block of docs/design/README.md "Area
  docs" (its Covers: line unchanged from the stub, plus Contract: and
  Tests:), no "Status: not yet migrated" line, and the sections that
  section lists, with numbered invariants. Under 40 KiB.
- tools/docs check passes.
- Every old section below is accounted for in your report.

## Inputs

- The plan, design-docs-tree.md in the goal's documents: "Layout rules",
  "Record formats", the io/codec.md rows of "Coverage" and "Where old
  content goes". goals.md there, goal io-network, is the request.
- docs/design/README.md: the doc, decision and open-record formats.
- Old sections: docs/io-design.md section 5 "Wire format";
  docs/io-implementation.md section 3 "Cursor", "CRC32C" and "Codec", and
  section 4 "Wire format" (4.1 to 4.4).
- Covered files: src/io/codec.c, src/io/codec.h, src/io/wire.h,
  src/io/cursor.c, src/io/cursor.h, src/io/crc32c.c, src/io/crc32c.h.
- tools/docs which PATH, for the decision and open records on each covered
  file.

## Scope

- Edit: docs/design/io/codec.md; the decision records whose first Governs:
  path is one of the covered files; new files in docs/design/open/.
- Excluded: docs/io-design.md, docs/io-implementation.md, every other doc
  under docs/design/ (sibling changes write io/link.md and io/stream.md at
  the same time), AGENTS.md, and all code, comments included (goal
  finish-tree rewrites comments citing the old documents).
- This doc holds every byte layout on the wire: frame, HELLO, MESSAGE and
  the stream frames of section 4.4. io/link.md and io/stream.md link here
  for bytes. src/io/wire.h also defines the store's on-disk structures:
  say so and link io/store-format.md, but leave their description to it.
- Link other docs by file (relative Markdown links); name sections in
  prose, not anchors.

## Steps

1. For each covered file run tools/docs which. Correct each record you own
   against the code, keeping its format.
2. Write the doc from the old sections: keep what is true, in the present
   tense; correct what is false; drop history, plans, and what a decision
   record already holds, citing it as decisions/<slug> instead.
3. Where the code looks wrong, add an open record (Kind: bug, gap or
   question); look in docs/design/open/ for an existing one first. Where a
   record you don't own is wrong, add an open record of Kind: doc naming it
   and the correction. Never fix code.

## Report

- A table of every old section above (each subsection of 4 too): moved,
  corrected (what was false and what is true), or dropped (why).
- Decision records you edited, and what changed in each.
- Open records you added, with their kind and one line each.
- The doc's size in bytes.
```

## Spec: link

```text
Link design doc

## Goal

Replace the stub docs/design/io/link.md with the full design doc of links,
nodes, authorization and the handshake, built from the old sections and
verified sentence by sentence against the covered files.

Acceptance:
- docs/design/io/link.md has the fixed block of docs/design/README.md "Area
  docs" (its Covers: line unchanged from the stub, plus Contract: and
  Tests:), no "Status: not yet migrated" line, and the sections that
  section lists, with numbered invariants. Under 40 KiB.
- tools/docs check passes.
- Every old section below is accounted for in your report.

## Inputs

- The plan, design-docs-tree.md in the goal's documents: "Layout rules",
  "Record formats", the io/link.md rows of "Coverage" and "Where old
  content goes". goals.md there, goal io-network, is the request.
- docs/design/README.md: the doc, decision and open-record formats.
- Old sections: docs/io-design.md section 5 "Links, nodes and
  authorization" and "Handshake modes and threat model";
  docs/io-implementation.md section 3 "Links".
- Covered files: src/io/link.c, src/io/link.h.
- tools/docs which PATH, for the decision and open records on each covered
  file.

## Scope

- Edit: docs/design/io/link.md; the decision records whose first Governs:
  path is a covered file; new files in docs/design/open/.
- Excluded: docs/io-design.md, docs/io-implementation.md, every other doc
  under docs/design/ (sibling changes write io/codec.md and io/stream.md at
  the same time), AGENTS.md, and all code, comments included (goal
  finish-tree rewrites comments citing the old documents).
- Byte layouts (frame, HELLO, MESSAGE) belong to io/codec.md: describe the
  handshake's behaviour, states and checks here and link io/codec.md for the
  bytes. Edges with the engine and the executor link io/engine.md and
  io/uring.md.
- Link other docs by file (relative Markdown links); name sections in
  prose, not anchors.
- The old "Links" section is large (about 280 lines): if the doc would pass
  40 KiB, drop what a decision record holds before anything else, and say
  so.

## Steps

1. For each covered file run tools/docs which. Correct each record you own
   against the code, keeping its format.
2. Write the doc from the old sections: keep what is true, in the present
   tense; correct what is false; drop history, plans, and what a decision
   record already holds, citing it as decisions/<slug> instead.
3. Where the code looks wrong, add an open record (Kind: bug, gap or
   question); look in docs/design/open/ for an existing one first. Where a
   record you don't own is wrong, add an open record of Kind: doc naming it
   and the correction. Never fix code.

## Report

- A table of every old section above, by subsection where it has them:
  moved, corrected (what was false and what is true), or dropped (why).
- Decision records you edited, and what changed in each.
- Open records you added, with their kind and one line each.
- The doc's size in bytes.
```

## Spec: stream

```text
Stream design doc

## Goal

Replace the stub docs/design/io/stream.md with the full design doc of bulk
streams, built from the old sections and verified sentence by sentence
against the covered files.

Acceptance:
- docs/design/io/stream.md has the fixed block of docs/design/README.md
  "Area docs" (its Covers: line unchanged from the stub, plus Contract: and
  Tests:), no "Status: not yet migrated" line, and the sections that
  section lists, with numbered invariants. Under 40 KiB.
- tools/docs check passes.
- Every old section below is accounted for in your report.

## Inputs

- The plan, design-docs-tree.md in the goal's documents: "Layout rules",
  "Record formats", the io/stream.md rows of "Coverage" and "Where old
  content goes". goals.md there, goal io-network, is the request.
- docs/design/README.md: the doc, decision and open-record formats.
- Old sections: docs/io-design.md section 5 "Bulk streams";
  docs/io-implementation.md section 3 "Streams".
- Covered files: src/io/stream.c, src/io/stream.h.
- tools/docs which PATH, for the decision and open records on each covered
  file.

## Scope

- Edit: docs/design/io/stream.md; the decision records whose first Governs:
  path is a covered file; new files in docs/design/open/.
- Excluded: docs/io-design.md, docs/io-implementation.md, every other doc
  under docs/design/ (sibling changes write io/codec.md and io/link.md at
  the same time), AGENTS.md, and all code, comments included (goal
  finish-tree rewrites comments citing the old documents).
- The stream frames' bytes belong to io/codec.md (old
  docs/io-implementation.md 4.4): describe behaviour here and link it.
  Edges with links, snapshots and the engine link io/link.md,
  io/snapshot.md and io/engine.md.
- Link other docs by file (relative Markdown links); name sections in
  prose, not anchors.

## Steps

1. For each covered file run tools/docs which. Correct each record you own
   against the code, keeping its format.
2. Write the doc from the old sections: keep what is true, in the present
   tense; correct what is false; drop history, plans, and what a decision
   record already holds, citing it as decisions/<slug> instead.
3. Where the code looks wrong, add an open record (Kind: bug, gap or
   question); look in docs/design/open/ for an existing one first. Where a
   record you don't own is wrong, add an open record of Kind: doc naming it
   and the correction. Never fix code.

## Report

- A table of every old section above, by subsection where it has them:
  moved, corrected (what was false and what is true), or dropped (why).
- Decision records you edited, and what changed in each.
- Open records you added, with their kind and one line each.
- The doc's size in bytes.
```
