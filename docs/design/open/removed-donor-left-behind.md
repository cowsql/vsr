# A removed member can wait for ever for the group it left

Kind: bug
Affects: `src/epochs.c`

Replay: `./tests/fuzzy/cluster 8 1 600 quiet 160`, which fails S6.

How it shows: a member that an epoch removed stays TRANSITIONING in phase
INSTALLED instead of retiring. It sends START_EPOCH to both groups on each
retry and gets no answer.

Why it happens: it retires on `n - f` promises (EPOCH_STARTED) of the new
group, or on committing the next boundary
(decisions/next-boundary-proves-handoff). When the promises are late or
lost and the group has meanwhile moved to a later epoch, its members drop a
START_EPOCH of the earlier one (`vsr_epochs_event`), and nobody sends the
removed member the next boundary, since it is in no later group. Nothing
else ends the wait. A member that had not yet copied the boundary is stuck
the same way in phase TRANSFERRING.

What would close it: a member past an epoch answers a START_EPOCH of that
epoch, with its promise or with NEW_EPOCH, and the removed member takes a
committed later epoch as proof that the handoff finished.
