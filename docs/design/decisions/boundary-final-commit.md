# Only a boundary waits for the final commit, and not for a stuck SEND

Governs: `src/protocol.c`, `src/protocol.h`, `tests/regression/dead_backup_apply.c`

A primary announces a committed entry, and so applies it, without waiting for
any peer. The one exception is the RECONFIGURE that ends the current epoch.
Before announcing it, the primary issues its commitment to every other member,
and stops waiting for a member whose SEND is still outstanding once `retry_ns`
has passed. Meanwhile a member gets a PREPARE only if that PREPARE carries the
whole commitment, and a plain COMMIT otherwise. Issuing the message is enough:
the wait does not ask whether the SEND succeeded.
docs/design/core/replication.md "Commit notification" has the rules.

Why: announcing a boundary changes the membership at once, and the old epoch's
envelope goes with it. Without the wait, the old group's backups would not
hear that the boundary is committed, and each would have to be told of the new
epoch by a peer. No other entry changes the membership, so there the wait
bought nothing and cost availability: a member more than `batch_entries`
behind is sent batches whose `committed` stops at the batch's end, so one dead
member stopped the primary applying and replying for good.

The wait may end early because the final commit only saves time. A committed
boundary is held by a quorum, and a member that missed the commit learns the
epoch from START_EPOCH or NEW_EPOCH and catches up through state transfer.
For the same reason the primary need not finish its wait: the START_EPOCH of a
live backup that got the final commit takes it into the new epoch at once. The
time limit matters when no such message arrives. A test of the wait itself
must hold those messages back, as `tests/regression/dead_backup_apply.c` does.

Rejected:

- No wait at all. Every live backup would miss the final commit in the
  ordinary case and take the slower way into the epoch.
- Catching a lagging member up with PREPAREs first. A dead one never
  acknowledges, so its batches never reach the commitment.
- Waiting for the SENDs to complete. The host may hold a SEND to a dead peer
  for as long as it likes, and a RETRY says nothing more than silence does.
- Sending past an outstanding SEND. `network_poll` keeps one SEND per peer,
  and a dead peer would take an operation slot for each one past it.
- A time per peer. It adds state to every peer, and the members are waited
  for together.
- Ending the wait for every member at the deadline. A live member that only
  lacked an operation slot would be left out.
