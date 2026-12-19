# A member that a later epoch leaves out retires at once

Governs: `src/epochs.c`, `src/transition.c`, `src/validate.c`

A replica that learns a later committed epoch from a peer looks for itself in both
groups of the descriptor. If neither names it, but its own configuration does, as a
member or as one that the last handoff removed, it was a member and is one no more.
It retires:

1. It ends its part in its own epoch as before any later epoch: the descriptor waits
   until the fence is safe (`EPOCH_NEW_FENCE`).
2. It then records `VSR_HARD_RETIRED` with the learned descriptor in phase
   `TRANSFERRING`. It copies no history, so this record may name a boundary past its
   commitment, like a record of an unfinished transfer.
3. Once the record is safe, its state is `RETIRED`.

A replica that its own configuration doesn't name either is a learner, and follows
the group into the learned epoch as before. One that the previous group of the
descriptor names is a removed donor of that epoch, and hands over as before.

A replica past an epoch answers a START_EPOCH of that epoch with NEW_EPOCH, whoever
sent it. The answer uses the one redirect slot; the sender asks again if it is lost.

Why:

- An epoch is proposed only after the handoff into the one before has finished
  (decisions/next-boundary-proves-handoff). So a descriptor whose previous group
  doesn't name the replica proves that some group without it holds the whole history
  and has promised to keep it. Nobody needs the replica as a donor any more.
- The history that it lacks may be gone, and an offer of its own epoch certainly is:
  the members that made such offers have moved on. Waiting for either has no end.
- A learner and a removed member that wait for an epoch's promises ask with
  START_EPOCH. The members that owe the answer drop it once they are in a later
  epoch, so without NEW_EPOCH the wait has no end.
- No new stored field is needed to tell a removed member from a learner. When the
  later descriptor arrives, the replica's own configuration still names it if it was a
  member.

A replica that was admitted and removed while it was away never knew that it was a
member. It can't tell, so it goes on as a learner, and the host stops it.

Rejected:

- Following the group as a learner. Nothing would ever tell the host that the replica
  is safe to stop, and a removed replica is never admitted again.
- Answering with the old promise. A member that skipped the epoch never made one,
  and one that did keeps no record of it after the next handoff.
- Retiring in the epoch that the replica knows. The record would name a group that it
  is still in, or a replica that started without a store would have no epoch to
  record: its seed isn't a descriptor.
- Copying the learned epoch's history first. It serves nobody, and a donor may not be
  there.
