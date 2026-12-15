# No test demotes a member in the proposal that replaces the rest

Kind: gap
Affects: `tests/fuzzy/scenario.c`, `tests/integration/epochs.c`

`docs/design/model.md` asks the validation matrix to cover demotion during disjoint
handoff. The tests cover demotion and disjoint handoff only as separate
proposals:

- `tests/integration/epochs` demotes a member in `same_members` and hands
  off to a disjoint group in `disjoint`, each in its own epoch change.
- The scheduler's flag `32` makes one change per `RECONFIGURE`: `propose`
  in `tests/fuzzy/scenario.c` picks one kind (admit, remove, role swap,
  change `f`, disjoint successor, epoch bump). Its disjoint successor is
  made only of warmed learners, so no member of the old group survives it.

No scenario keeps one member of the old group, demoted to a witness, in a
proposal that replaces every other member.

A case in `tests/integration/epochs`, or a scheduler change kind that keeps
one current member with the witness role next to warmed learners, would
close it.
