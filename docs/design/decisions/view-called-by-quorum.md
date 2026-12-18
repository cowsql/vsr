# A member raises its view by a timeout only once a quorum called for it

Governs: `src/transition.c`

A view round (`ROUND_VIEW` with no target) has no election timer until it
holds START_VIEW_CHANGE from `q = count - faults` members, itself among them.
At that q-th call the timer is armed `view_timeout_ns` ahead, once per round;
until then none is reported, and the round stays in its view and repeats its
call every `retry_ns`, which stores nothing. The member's own call counts only
once its hard state for the view is safe, so a member that can't store never
counts itself.

Every other timer that raises the view keeps its rule: a NORMAL backup's, a
catch-up's, a backup's transfer after START_VIEW, the new primary's transfer.
Each runs in a view a quorum called for: a NORMAL view, one whose primary sent
PREPARE, COMMIT or START_VIEW, or one where the primary counted `q` votes.
`restart_selection`'s move to the next view, after the primary had `q` votes,
is no timeout.

Why: a member that hears nobody used to go to the next view at each view
timeout and store a hard state each time. With entries nobody committed, those
records kept the slots behind them, and a member that couldn't read to move its
tail (decisions/uncommitted-tail-moves) filled its log; on its return its
higher view removed a healthy primary. Under this rule a member that hears
nobody goes at most one view past the last view a quorum called for, and
stores that view's hard state once: a cut-off member stores a bounded number
of records however long it is away, and removes a healthy primary at most once
per return. Liveness holds: START_VIEW_CHANGE of a higher view still moves a
member to it, so connected members meet in the highest view among them and
hold each other's calls; calls repeat every `retry_ns`; a round whose primary
is dead holds `q` calls and moves on at its timer; witnesses call and count
toward `q`; a group of one is its own quorum.

The timer starts at the q-th call, not on entering the view: a timer that
expired while the round lacked a quorum would move the member on at once when
the quorum arrives, and abort the view change the quorum just called.

Rejected:

- Pre-vote, asking the others before raising a view: a new message, and a
  member must still store something to answer it. The called view needs
  nothing new on the wire.
- Storing a view only when it differs from the stored one in more than its
  number: the records stop, but the view still runs away, and the return still
  removes the primary, as often as the member was away.
- A growing back-off of the election timer: views still rise without bound,
  only slower.
