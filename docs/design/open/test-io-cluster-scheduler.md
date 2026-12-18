# The seeded I/O scheduler runs no membership change

Kind: gap
Affects: `tests/fuzzy/iocluster.c`, `tests/fuzzy/iocluster.h`

`tests/fuzzy/iocluster` ([iocluster.md](../iocluster.md)) explores schedules
of real engines, cores and stores from a seed. Every run keeps its seed
membership in epoch 0: no RECONFIGURE, learner, witness or replaced member.
So its client programs see one epoch too: no `NEW_EPOCH` reaches a lane or a
read of `vsr-client.h` there. Flag `32` is kept for membership changes, with the
core scheduler's meaning.

What would close it: membership changes as a family of iocluster, under flag
`32`, in `make check` with a small default seed count, with its oracles over
more than one epoch.
