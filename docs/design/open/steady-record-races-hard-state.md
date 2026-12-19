# A STEADY record and another hard state undo each other

Kind: bug
Affects: `src/epochs.c`, `src/transition.c`

Replay: `./tests/fuzzy/cluster 249 1 600 quiet 160`.

How it shows: a primary sends START_VIEW while its stored state is
VIEW_CHANGE, which H6 refuses. In seed 851 the stored phase goes back from
STEADY to INSTALLED and the stored role from witness to full, and H7 refuses
the witness's DROP of its image, since a later revision than the DROP names
says full and needs the image. In seed 1517 a member answers a GET_STATE with a
last normal view older than the one it has stored, which H8 refuses.

Why it happens: a hard-state store carries the whole record, built from
memory, and memory takes a change only in a poll after its store is safe. A
store built in between undoes the change:

- `normal_phase` waits for its NORMAL record to be safe. The epoch module is
  polled before it, finds nothing in flight, and `persist_phase` stores
  STEADY from a status that still says VIEW_CHANGE (seed 249).
- `persist_phase` stores STEADY and the new role. Before the epoch module
  takes them up, a store of the commitment is built from the phase
  INSTALLED and the old role (seed 851).
- `persist_phase` stores INSTALLED with the view as the last normal view.
  Until the epoch module takes it up, an offer still carries the older one
  (seed 1517). A catch-up, a warm-up and a recovery refuse such an offer. An
  epoch transfer that takes it ends in the older view, which claims less than
  the sender could.

The later store wins, so a restart from the store finds the older state, and
the replica acts in the meantime on a state its store doesn't have.

No committed write can be lost this way under `VSR_DURABLE`. This follows from
the code, no test shows it:

- The record that returns to VIEW_CHANGE doesn't return to the older last
  normal view. `replay_phase` sets `last_normal_view` in memory as it issues
  the NORMAL record of view `V`, and `persist_phase` stores only once that
  record is safe, so its record says VIEW_CHANGE in `V`, last normal in `V`.
- A primary that restarts from that record changes to `V` again, and its vote
  ranks at `V`. Its log has every entry that any member holds in `V`, since it
  sends a PREPARE only once its own copy is durable. So no longer log of an
  older view outranks it, and no log of `V` is longer.
- A recovery or a catch-up that ends with the same overwrite costs only
  another recovery or view change.
- A record that goes back to INSTALLED, or to the older role, keeps its view,
  its last normal view and its commitment, since all three come from memory,
  which has them by then. The handoff is done again. What can suffer is the
  restart: a witness whose record says full installs the image of its anchor,
  which it never had or has dropped.

What would close it: build each record from the last one issued, or take up
a stored state before another record is built.
