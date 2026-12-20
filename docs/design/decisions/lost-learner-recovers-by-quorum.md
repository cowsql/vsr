# A replica that restarts without its state owes a quorum recovery in any group

Governs: `src/transition.c`, `src/epochs.c`

A replica that starts with RECOVER and has no store, or one kept under
`VSR_REPLICATED`, owes a quorum recovery, also when neither its seed nor its
stored group names it. It warms up as a learner meanwhile, and pays in the
first epoch that names it where a quorum of other members can answer. A
member with `f = 0` stays RECOVERING. Every hard state records whether one
is owed (`recovery_owed`). A replica that starts with JOIN owes
none, and neither does one whose `VSR_DURABLE` store survived and records none.
Ordinary warm-up and epoch promise collection do not clear a debt.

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
it, or while it is RECOVERING in a group that names it.

The price: a RECONFIGURE that names more than `f` replicas that still owe never
finishes its handoff, and the core doesn't refuse it. docs/vsr-api.md "Initialization"
tells operators how to avoid it.

Rejected:

- Installing from one donor with `f = 0`. Even a current donor can lack a
  proposal the recovering replica made as primary. A previous-group donor
  or a saved partial transfer need not hold any later committed entries.
  The missing member is already beyond the group's fault tolerance.

- A learner-only recovery round was tried and removed. It asked a quorum of
  the group the learner followed to prove that it hadn't yet ended, so the
  learner couldn't have voted in a later epoch. This added a round to warm-up
  and a nonmember reply slot on each member, neither part of the paper's
  recovery. Replacing a failed member needs neither: the learner counts against
  the new group's `f` and recovers from its remaining quorum.

- Requiring it only when no store is left. Under `VSR_REPLICATED` a power cut
  loses what wasn't flushed, so a surviving store can be older than the
  admission.
- Leaving the loss as a known problem: it breaks the one promise the library
  makes, within its failure model.
- Making every learner that restarts owe one, which needs nothing stored. A group
  could then not be replaced by durable learners that were only restarted.
- A new hard state for a learner that owes nothing. It can't describe the other
  cases above.
