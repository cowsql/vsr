# A learner that is behind counts as unavailable in the group that admits it

Governs: `src/epochs.c`, `tests/fuzzy/scenario.c`, `tests/fuzzy/iocluster_members.c`

When a RECONFIGURE is proposed, a learner it names that isn't yet in the epoch the
RECONFIGURE ends counts as unavailable. Together with the members that are down or
lost their state, at most `f` of the new group may be (docs/protocol.md "Epoch handoff
and witnesses"). The host checks it by the epoch in the learner's own `vsr_status`.
The core doesn't check it.

A late learner that was named may know only retired members. The host then starts it
again with a seed that names a current one (decisions/restarted-replica-asks-its-seed).

Why:

- The old group sends START_EPOCH to the new members. A replica takes a later epoch only
  from a member of its configuration or of its seed. A learner that missed an epoch may
  know neither the old group nor the new one, so it never promises. With more than `f`
  such learners the new group can't gather `q` promises, and the old group takes no more
  writes by then: everything stops.
- Starting such learners again doesn't help if no replica that serves the new epoch is
  left to tell them. With at most `f` of them, `q` others hold the epoch and answer.
- The rule for members without state is the same, for the same quorum, so a host has one
  count to keep.
- One handoff runs at a time. A learner that is in the epoch when the RECONFIGURE is
  proposed is still in it at the boundary, so one look before the proposal is enough.

Rejected:

- Naming no late learner at all. It forbids changes that work: up to `f` of them are
  tolerated like any other member that is away.
- A check in the core. The primary can't see a learner's epoch, and a learner's progress
  isn't part of the log.
- A seed that also names the previous group until the handoff is done. It asks more of
  every restart, and works only while that group's machines still run.
- Taking the epoch from a sender that the replica doesn't know. Who may report a later
  epoch is part of the trust model (docs/protocol.md "Epoch handoff and witnesses").
