# Messages from before a crash

This page belongs to the [protocol contract](protocol.md): why no message of a replica's earlier run completes a quorum that its later run does not support.

A run is one start of a replica, named by its incarnation. Incarnations have no
order. A member that loses its state recovers from the others, perhaps into a
lower view than it had reached, while messages of its earlier run are still on
their way. The argument is within one restart number. At most `f` members are
without their state at a time, but over time every member can have restarted.
This section says why no message of an earlier run completes a quorum that the
later run does not support.

**A view is established.** Let a primary select in view `v`, and let `T` be the
moment it drew that round's nonce. Each voter had called before `T` and voted
after it, in the same run, and a run that takes part never lowers its view: only
a recovery does, before it completes. So at `T` the `q`
voters were in view `v` together, and at most `n - q = f` members were below it.
From then on that set only shrinks. A member outside it that loses its state
needs `q` answers made after its restart; since `q > f`, one of them comes from a
member outside the set; and a recovery ends in the highest view it is told of,
so the member comes back in `v` or above. No quorum can form below `v` after `T`.
An epoch's initial view (`VSR_VIEW_FIRST(number)`) is established from the start.

Both halves are needed. Votes that only name their run prove nothing about the
present: the primary may not know of a restart that another voter knows of. Votes
that only echo a nonce drawn on entering the view prove that each voter was there
at some time, not all at once: with five members, one can vote, crash, recover
below the view from the three others, and help commit there before the last of them
votes.

**A view that a member stored.** A member may have stored view `v`, because it
called `v` or voted in it, and recover after a crash from `q` members that answer
from below `v`. Then no vote of its earlier run counts in a round of `v`, neither
before nor later. If one did, the moment `T` of that round would precede the vote,
and so the crash, and from `T` on at most `f` members would be below `v`. But `q`
members answered from below it after the restart, and `q > f`. Fewer answers prove
nothing, so until it holds `q` of them the member keeps the view it stored. Its
last normal view is different: that view was established, so no quorum answers
from below it, and the member refuses a response that does.

**DO_VIEW_CHANGE.** The history selected for `v` holds every entry that `q`
members ever acknowledged in a lower view `w`. Some voter `X` is among them. It
acknowledged before the run that voted called, because from that call on it was
never again below `v`. From that acknowledgment to its vote, each history `X` held was of view `w`
or a higher one: its own log, one it installed, or one it recovered, and `w` was
established before `X` acknowledged in it. A history of view `w` that `X`
recovered was sent after the restart by the primary of `w`, which had the entry
before it sent the PREPARE. A history of a view between `w` and `v` holds the
entry by this same argument for that view. So `X` offered it, and so does the
best offer, whose last normal view is `w` or between `w` and `v`.

**PREPARE_OK** therefore counts whenever it arrives in its view. Its sender may
have lost the entry since, but it recovers it, or a later view that holds it,
before it votes again. A witness may recover it only as part of a checkpoint that
it names and doesn't hold, and then `f + 1` full members hold the entry before
the witness votes again ([protocol-epoch.md](protocol-epoch.md) "Epoch handoff and witnesses").

**START_VIEW_CHANGE** of an earlier run can move members to a higher view, which is
always safe, and can start a round, which the vote of the later run then fails to
match. The later run's next call starts a round that it can complete.

**READ_ACK** echoes a nonce drawn after the read was admitted. If a higher view
had committed an entry by then, it had been established, at most `f` members were
below it, and fewer than `q` could confirm the lower view. A read of an epoch
can't miss a write of the next one either. The boundary was committed in some
view of the old epoch, and at most `f` members were left below that view. The
primary of that view was the first to know, and left the epoch with it. The
primary of a higher view inherited the boundary as its last entry, and a read
needs a committed entry of the current view, which can't precede it.

**EPOCH_STARTED** counts after its sender lost its state. Donors retire on `q`
promises, `f + 1` of them from full members, and at most `f` members are without
their state at a time. One that lost its state stays among those `f` until it has
recovered in the new epoch ([protocol-epoch.md](protocol-epoch.md) "Epoch handoff and witnesses"), where every history
passes the boundary. So some full member always holds what was promised.

**CHECKPOINT** counts in the same way. A full member that has recovered holds the
complete history again, in its checkpoint or its log, through every position it
advertised, because that position was committed. Of `f + 1` full members that
advertised a position, at least one holds it at any time.

**RECOVERY_RESPONSE** echoes a nonce of the run that recovers, or that settles a
learner's debt. **START_VIEW**,
**PREPARE** and **COMMIT** state facts about an established view that stay true
after their sender crashed; a primary that lost its state never leads the same
view again, because only that view's primary could restore it. The exception is
an epoch with `f = 0` that it learns after the loss ("Epoch handoff and
witnesses"). **NEW_STATE** and **LOG** answer one fetch by nonce and name a
revision of one run.
