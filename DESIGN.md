# Designing vsr

Read this before you plan work, write or review a design, or edit anything
under `docs/`. [AGENTS.md](AGENTS.md) holds the rules for all work.

## Find the current design

1. Run `tools/docs which PATH...` on the files the work touches. It prints
   the area doc that covers each one, the decisions that govern it and the
   open problems that affect it.
2. Read the area doc's purpose and invariants, then the sections you need.
   Read the decisions and open problems whose names bear on the work.
3. Follow the area doc's `Contract:` line for what users are promised.

| Document | Holds |
| --- | --- |
| [docs/design/model.md](docs/design/model.md) | the failure model, and the guarantees every area relies on |
| [docs/protocol.md](docs/protocol.md) | the protocol's obligations: quorums, view change, recovery, epochs, reads |
| [docs/vsr-api.md](docs/vsr-api.md) | the rules for driving the core and executing its operations |
| `include/*.h` | the public types and calls |
| `docs/design/core/`, `docs/design/io/`, `client.md`, `sim.md` | the area docs; each `overview.md` maps its directory |
| [docs/design/testing.md](docs/design/testing.md) | the test layers, what each proves and leaves unproved, and the validation matrix |
| [docs/design/harnesses.md](docs/design/harnesses.md) | the oracles the tests check, and the harnesses in `tests/lib/` |
| `docs/design/decisions/`, `docs/design/open/` | one record for each decision and each open problem |
| [docs/papers.md](docs/papers.md) | the papers vsr builds on, where to download them, and where vsr differs |

## Principles

vsr keeps to the ideas of *Viewstamped Replication Revisited* (Liskov and
Cowling, 2012), in both durability modes. It doesn't depart from them, invent
techniques of its own, or try to be clever about cases that the paper treats
as permanent failures. Such a case is permanent in vsr too, and is reported.

- Keep batching, capacity, durability and timing choices explicit. Measure
  what each supported choice costs instead of assuming that one setting
  suits every host.
- Before you reopen a choice, read its decision record: `Rejected:` says
  what lost and why.
- Say how each guarantee will be proved, and by which test layer.

## Where a design goes

There are three kinds of document, each with its own rule.

1. **Current design** describes the code as it is, in the present tense,
   with no history and no plans.
2. **Drafts** propose work. A draft lives in the documents of the temper
   chat that writes it, never in the repository, and temper hands it to the
   goals and changes that build it.
3. **Decisions** record why the design is as it is, one file each.

The work that builds a draft moves what lasts into the design tree: the
design as built, and its decisions. On a goal's branch the design may be
written before its code; by the time the branch lands on `main`, the two
agree.

When what was built departs from the design, change the design to say what
the code does, and give the choice its decision record. If the code is what
is wrong, fix it or add an open problem. Never leave a known disagreement
unrecorded.

## Edit the tree

[docs/design/README.md](docs/design/README.md) gives the layout, the record
formats and the size limits. Read it before you add or restructure a
document.

- Cite a decision as `decisions/<slug>` and an open problem as
  `open/<slug>`.
- Add a file to a directory of records instead of growing a list.
- A change that closes an open problem deletes its record.
- Split a document that would grow past its limit.

Run `tools/docs check` before you finish. It checks structure: coverage,
links, citations, records and sizes. It can't tell whether a sentence is
true, so compare what you wrote with the code.
