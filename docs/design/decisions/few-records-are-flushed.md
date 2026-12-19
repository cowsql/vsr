# Replicated mode flushes the few records that others rely on after an outage

Governs: `src/protocol.c`, `src/epochs.c`, `src/transition.c`

Under `VSR_REPLICATED` nothing counts as safe past a marked hard state until
SYNC covers it. An epoch handoff marks two records: the first one that holds
the boundary of its non-genesis epoch as committed, and the one that enters
INSTALLED. The same internal check marks a rise in the promised ballot or in
the restart number of the last normal view. The whole-group restart round
that uses those two checks is not implemented.

In return a restart with an intact store owes a quorum recovery only in the epoch that its
store names, and only if the store says INSTALLED or STEADY there and the group names the
replica. `recovery_owed` in the hard state says why a recovery is owed: for a restart, or
for a lost store. The second goes from epoch to epoch until it is paid, the first doesn't.

Why:

- An outage in the middle of a membership change could leave the old group and the new one
  each unable to tell that the other exists. Whoever is told of an epoch must be able to
  rely on a disk that holds its boundary. If the full primary reports the boundary committed
  in the old epoch before its own new-epoch record is durable, a witness might be the only
  replica to flush that descriptor before power goes. Its disk cannot supply the payloads.
  The primary therefore uses the existing boundary flush as the barrier for that report too.
- After such an outage no member of the new group is NORMAL. If each restarted learner and
  donor owed a quorum recovery, they would all wait for each other.
- A vote in a restart number or in an epoch must not be forgotten by a replica whose store
  is there. Then "my store names an earlier one" proves that it never voted in the later
  one.
- Ordinary replicated writes still need only readable storage. Only an
  outstanding marked record stalls the safe prefix for a flush.

A SYNC covers everything stored before it, so the history that the record speaks of is
durable with it. The full old primary waits for that existing boundary flush
even for the last old-view COMMIT or PREPARE (decisions/boundary-final-commit),
so a witness cannot leave the new epoch without a full donor after reboot.

Rejected:

- **No flush at all, as before.** The round would need the members of every later epoch
  that may exist, which nobody can name.
- **A flush of the restart number only.** It leaves the membership change open.
- **One flush after each change of primary,** of the first NORMAL record of each view, before
  the member acknowledges anything in it. It would save a write that a member which stayed up
  had confirmed only to an earlier primary than the one that answered it
  (`docs/protocol-restart.md` "Why a survivor's acknowledgment is enough"). But each change of
  primary would wait for the disk, so a member with a slow or stuck disk couldn't confirm
  writes just then. The loss is rare, needs five members or more, and is reported.
- **Keeping the debt of every restart.** It is safe, but after an outage in a handoff
  nobody could pay it.
