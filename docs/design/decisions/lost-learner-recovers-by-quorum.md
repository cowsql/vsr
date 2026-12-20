# A replica that restarts without its state owes a quorum recovery in any group

Governs: `src/transition.c`, `src/epochs.c`

A replica that starts with RECOVER without a usable store owes quorum recovery
(`VSR_OWED_STORE`), also when its seed does not name it. It warms up as a learner meanwhile, and pays in the
first epoch that names it and tolerates a fault, unless a quorum of a group that
doesn't name it has shown before that it can't have voted later
(decisions/learner-settles-its-debt). Every hard state records
whether one is owed (`recovery_owed`). A replica that starts with JOIN owes
none. A learner with an intact store incurs no new debt in either durability
mode: the installation record a vote would require could not have been lost
from that store (decisions/few-records-are-flushed).

Why: the seed only says which group the replica knew first. A replica that a
RECONFIGURE admitted votes in the new group, and after losing its state it
restarts with a seed that doesn't name it. Taken for a learner that never voted,
it installed the new epoch from one donor. When that donor had missed a write
that the replica had acknowledged, the two could elect a primary without it,
although the client had been told OK.

The debt is stored because warming up stores too. A replica that lost its disk,
warmed up and restarted again finds a durable store, which looks like that of a
learner that never lost anything.

`recovery_owed` is a field of its own rather than a state, because a replica can
owe a recovery while it warms up, while it installs an epoch that doesn't name
it, and while it is NORMAL in a group with `f = 0`, where no quorum recovery can
complete.

The price: a RECONFIGURE that names more than `f` replicas that still owe never
finishes its handoff, and the core doesn't refuse it. docs/vsr-api.md "Initialization"
tells operators how to avoid it.

Rejected:

- Requiring no debt when a later restart finds a store. A learner can have
  created that store after losing the one that recorded its admission.
- Leaving the loss as a known problem: it breaks the one promise the library
  makes, within its failure model.
- Making every learner that restarts owe one, which needs nothing stored. A group
  could then not be replaced by durable learners that were only restarted.
- A new hard state for a learner that owes nothing. It can't describe the other
  two cases above.
