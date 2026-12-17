# A witness that lost its state recovers after f + 1 full members hold the prefix

Governs: `src/transition.c`

A RECOVERY_RESPONSE from a member other than the primary carries the last op its
sender has stored, still without a state. A replica that the current group names
as a witness selects a recovery offer with a checkpoint only once `f + 1` full
members, the primary among them, have answered in the recovered view with a
number at or past the checkpoint's op. Until then it stays RECOVERING and asks
again.

A full member that isn't rebuilding, and holds the entry a selected checkpoint
closes with, keeps its own prefix and doesn't fetch the image. One that recovers
does the same if it can rebuild its application from its own checkpoint
(decisions/replay-keeps-stored-results).

Why: a recovered witness holds only the name of the checkpoint, none of the
prefix behind it. Before it lost its state it may have been in every quorum that
committed that prefix. With three members, the primary and the witness commit
while the other full member lags. If the witness then recovers from the primary
at once and the primary loses its state next, nobody has the prefix, though never
more than one member was down. After the wait, `f + 1` full members hold it, and
at least one of them keeps it through any `f` failures.

While it waits, the witness is one of the `f` members the group can do without.
The wait ends once enough full members are back and have caught up. None of them
waits for this witness: a full member recovers from `q` others, and a NORMAL one
that lags catches up from the primary.

Keeping the prefix belongs to the same rule. The members that answered hold the
prefix, but perhaps not the image the witness names: its only copy may have been
the primary's. A full member that tried to fetch it would fail in every view.

The cost: while a full member that the count needs is gone for good, a witness
that lost its state stays RECOVERING until a RECONFIGURE replaces that member.

Rejected:

- Counting CHECKPOINT advertisements. Only NORMAL full members that have
  published an image send them, and a published image can stay behind the anchor
  although the log reaches past it.
- Counting a witness that holds the prefix. Its number can't tell a prefix it
  holds from one that it skipped with an anchor of its own.
- Sending the witness the entries instead of the anchor. The primary may have
  trimmed them.
