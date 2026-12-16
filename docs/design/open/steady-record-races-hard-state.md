# A STEADY record and another hard state undo each other

Kind: bug
Affects: `src/epochs.c`, `src/transition.c`

Replay: `./tests/fuzzy/cluster 120 1 600 quiet 160`.

How it shows: a primary sends START_VIEW while its stored state is
VIEW_CHANGE, which H6 refuses. In seed 130 the stored phase goes back from
STEADY to INSTALLED and the stored role from witness to full, and H5 refuses
the witness's next anchor.

Why it happens: a hard-state store carries the whole record, built from
memory, and memory takes a change only in a poll after its store is safe. A
store built in between undoes the change:

- `normal_phase` waits for its NORMAL record to be safe. The epoch module is
  polled before it, finds nothing in flight, and `persist_phase` stores
  STEADY from a status that still says VIEW_CHANGE (seed 120).
- `persist_phase` stores STEADY and the new role. Before the epoch module
  takes them up, a store of the commitment is built from the phase
  INSTALLED and the old role (seed 130).

The later store wins, so a restart from the store finds the older state, and
the replica acts in the meantime on a state its store doesn't have.

What would close it: build each record from the last one issued, or take up
a stored state before another record is built.
