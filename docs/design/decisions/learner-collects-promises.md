# A learner reaches STEADY by collecting the members' promises

Governs: `src/epochs.c`

A learner is a replica in neither group of the handoff. To reach `STEADY`
it collects the same distinct EPOCH_STARTED promises a member needs:
`count - faults` current members, `faults + 1` of them full. It asks for
them with START_EPOCH. A current member that has already promised answers
it with a unicast EPOCH_STARTED. The member keeps one learner reply slot
(`learner` in `struct vsr_epochs`), and the learner retransmits START_EPOCH
until it is `STEADY`. A member that has moved on to a later epoch answers it with
NEW_EPOCH, and the learner follows (decisions/left-out-member-retires). At `STEADY` the learner persists
`VSR_HARD_RECOVERING` and returns to `WARMING`, never `RETIRED`. A later
RECONFIGURE admits it like a learner that joined at epoch 0. If it owed a
quorum recovery, collecting these promises does not clear the debt; it recovers
as a member after admission to a group that tolerates a fault
(decisions/lost-learner-recovers-by-quorum).

Why:

- Members announce only to the current and previous groups, so a learner
  would otherwise never be sent a promise. Without one it would stay
  `TRANSITIONING`.
- The reply only resends a promise the member already owes both groups. It
  adds no vote and no retention obligation, and leaves the voting,
  retention and donor-retirement rules unchanged.
- Promise collection reuses the existing quorum and full-member rule
  unchanged.
- One reply slot is enough, because a reply lost to a concurrent learner is
  requested again.
- A learner left out of the membership is not a removed donor. Retiring it
  would leave a tombstone that stops its later admission.

The contract states this in docs/protocol.md "Epoch handoff and
witnesses". The code's comments in `src/epochs.c` (`vsr_epochs_event`, `send_announcements`,
`persist_phase`) give the same reasons.

Rejected:

- Adopting `STEADY` from a peer's phase, for example the phase in a
  START_EPOCH or NEW_EPOCH descriptor. The contract says a peer's phase
  never establishes the receiver's readiness, and descriptors carry their
  owner's local progress only.
- Treating a learner at `STEADY` like a removed member and retiring it.
  That would prevent its admission.
