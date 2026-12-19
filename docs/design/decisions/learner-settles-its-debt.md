# A learner settles the recovery it owes before it is admitted

Governs: `src/transition.c`

A learner that owes a quorum recovery
(decisions/lost-learner-recovers-by-quorum) can prove that no earlier run of it voted
in an epoch after the one it follows. It does so while it warms up:

1. In a STEADY epoch `e`, which doesn't name it, it sends RECOVERY with a fresh nonce to
   every member of `e`. A NORMAL member answers as it answers a recovering member. It
   keeps one slot for a learner's request; the learner asks again if its request is
   overwritten.
2. The learner counts the answers by the rules of a recovery: all from one view, the
   highest it was told of. It needs `q = n - f` of them, the primary of that view among
   them.
3. It warms up from that primary's offer, and so holds that history to its end.
4. If that history has no RECONFIGURE of `e`, committed or not, the learner owes nothing
   any more. Its next hard state says so (`recovery_owed`), and a later epoch that names
   it can be installed from one donor.

Otherwise the debt stays, and it tries again. The learner is WARMING all the while. It
takes turns: one idle heartbeat starts this round, the next one the warm-up from a
single member, so it still follows a group that has no quorum to answer.

Why:

- A boundary that was committed before the nonce was drawn is in every history that `q`
  NORMAL members of `e` can answer with (docs/protocol.md "Messages from before a
  crash"). If it isn't there, `e` hadn't ended when this run began, so no later epoch
  existed for an earlier run to vote in. In `e` and the epochs before it the learner
  won't vote again.
- A RECONFIGURE that isn't known to be committed counts as one that is: those who know
  may have left for the next epoch.
- A RECONFIGURE is the last entry of its epoch. So the learner has to see the end of the
  history, which the warm-up brings anyway.
- Without this, each learner that restarted without durable state counts against the
  `f` of the group that admits it. A restart with an intact store incurs no
  new debt for a learner.
- The debt is forgotten in memory first. A crash before the record is stored leaves it
  owed, which is safe.

The host can't see whether a learner still owes. One that has been WARMING in the
group's epoch for a few heartbeats, while a quorum of the group was NORMAL, owes
nothing.

Rejected:

- Reading the answer from one donor. It may have missed the boundary.
- Believing the host that the learner never voted. JOIN says that, and a wrong JOIN
  loses a write.
- Keeping the learner RECOVERING until it has settled. It would look like a member that
  can't serve, and a group without a quorum would keep it from following.
