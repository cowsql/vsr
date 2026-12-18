# A member whose log is full can't replace an uncommitted entry

Kind: bug
Affects: `src/transition.c`, `src/io/store.c`

Replay: `./tests/fuzzy/iocluster 6 1 200 quiet 1727`, which fails I6. Its log is
fixed at the fewest slots, 3, with one entry a batch.

How it shows: the primary is `NORMAL` with one entry that doesn't commit and
`VSR_WAITING_QUORUM`, and the backup it needs stays `VIEW_CHANGE` in the same view
for good, its room 0. Each has applied and checkpointed everything that is
committed. The group answers `BUSY` to every request.

Why it happens, read from both members' state at the end of seed 6:

1. The backup holds an uncommitted entry at op 33, last `NORMAL` in view 5. The
   primary of view 36 holds another one there, a RECONFIGURE.
2. The backup's catch-up selects the primary's history and has to replace the
   entry. `append_chunk` takes an entry that replaces one only with room for one
   more, "since only the host knows when the one it replaces gives any back".
3. The store counts the old entry, so its number stays 0 for as long as that is
   there. Two limits of [io/store-room.md](../io/store-room.md) "The room for
   entries" say so here: the slots take `most` 1 open op, which is this one, and
   `max_entries` is 1. Both slots but the current one are free: moving the tail
   (decisions/uncommitted-tail-moves) has done what it can, and raises neither.
4. Nothing else ends it: `starve` gives the selection up, and the next round
   selects the same.

That decision lets two short members go on when one lacks an entry of the
other's. Here the backup lacks none: it holds the wrong one. By the code, a
larger log meets the same at its own bound, and no membership change is needed,
only a tail that fills the bound and differs from the primary's; no run has shown
either.

What would close it: an entry that replaces one counts as no new open entry, so
that a TRUNCATE with its APPEND fits whenever the copy it owes does, or the store
reports the room it would have after a TRUNCATE to a given op. The regression
test fills the bound, on the smallest log, with an entry that the next view's
primary doesn't hold.
