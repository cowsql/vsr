# A recovery ends in the view it is told of, even below the stored one

Governs: `src/transition.c`, `tests/lib/memory.c`

A recovering member counts responses from any view at or above its last normal
view, and recovers in the highest view that its run is told of. That view may be
below the one it stored. It stores the lower view only once it holds `q` responses
from it, the primary's offer among them. So within an epoch a stored view falls
only in a RECOVERING record.

Why: a member that is cut off calls a view alone and stores it
(decisions/view-called-by-quorum). If it crashes then, its group has never left
the lower view and has no reason to. A member that refused every answer from below
its stored view would never recover, and no restart would help. A crashed node can
always start again.

The stored view protects a vote that may still count. `q` responses from below it,
made after the restart, prove that none does: a round of that view which counted
the vote would have left at most `f` members below it (docs/protocol.md "Messages
from before a crash", decisions/votes-confirmed-in-rounds). Fewer responses prove
nothing, so the member keeps the stored view until it holds them. Its last normal
view was established, so it stays a floor.

Rejected:

- Making the peers move to the recovering member's view, or past it. A healthy
  group would change its view for each such restart, and a recovering member would
  need a way to call a view, which it must not do.
- Taking the lower view at the first response. One member below the stored view
  proves nothing, and a crash right after would have lost the fence.
- Storing whether a view was only called or also voted in. It changes the log
  format, and a vote needs the same proof anyway.
