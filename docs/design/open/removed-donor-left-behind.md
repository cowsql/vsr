# A replica outside the group can wait for ever for an old epoch's promises

Kind: bug
Affects: `src/epochs.c`

Replay: `./tests/fuzzy/cluster 10 1 600 quiet 160`, which fails S6.
Replay: `./tests/fuzzy/cluster_late_membership 2424 1 600 quiet 160`, which
fails S6 with a removed witness, node 5, waiting in phase TRANSFERRING.

How it shows: a learner, or a member that an epoch removed, stays
TRANSITIONING in phase INSTALLED. The learner doesn't go back to WARMING and
the member doesn't retire. It sends START_EPOCH to both groups on each retry
and gets no answer. In seed 10 it is a learner, node 8.

Why it happens: it ends the wait on `n - f` promises (EPOCH_STARTED) of the
new group, or on committing the next boundary
(decisions/next-boundary-proves-handoff). When the promises are late or lost
and the group has meanwhile moved to a later epoch, its members drop a
START_EPOCH of the earlier one (`vsr_epochs_event`), and nobody sends it the
next boundary, since it is in no later group. Nothing else ends the wait. A
member that had not yet copied the boundary is stuck the same way in phase
TRANSFERRING.

What would close it: a member past an epoch answers a START_EPOCH of that
epoch, with its promise or with NEW_EPOCH, and the one that waits takes a
committed later epoch as proof that the handoff finished.
