# The final old-epoch commitment follows the boundary flush, not a stuck SEND

Governs: `src/epochs.c`, `src/protocol.c`, `tests/regression/dead_backup_apply.c`

A primary applies ordinary committed entries without waiting for a peer. For the
RECONFIGURE that ends its epoch, it enters the new epoch and persists the new
descriptor with its boundary committed. Before applying the boundary, it tries
to issue one final announcement of the commitment to each other old member.
Both COMMIT and a PREPARE carrying that commitment retain the old epoch and view
and wait for the existing boundary flush (decisions/few-records-are-flushed).

Issuing is enough. An old peer whose SEND is still outstanding `retry_ns` after
the boundary becomes safe can be skipped. One that merely lacks an operation
slot is not skipped. The primary sends PREPARE only if its cached entries can
carry the whole commitment. Otherwise it sends COMMIT, without loading or
waiting for a lagging peer to catch up.

Why:

- A witness may learn the new epoch from either old message, and flush it while
  the disks of other old members are stalled. If the primary's disk hasn't
  preserved a full copy through the boundary, an outage can leave only the
  witness able to identify the new epoch, but unable to supply the application
  history. The primary's durable new descriptor also lets it restart and
  serve as a full donor before any such old message is sent.
- Keeping the old envelope lets old backups learn the boundary without
  transferring from another replica. It is an optimization, not a second
  fence: peers that miss the final send learn the new epoch from START_EPOCH
  or NEW_EPOCH. The notices need not be reconstructed on restart.
- A dead peer never acknowledges another PREPARE. Waiting for all the peer's
  acknowledgments, or for its pending SEND to complete, could block the group.

Rejected:

- Send the final commitment before the new descriptor is durable. A witness
  can then be the only durable holder of the new epoch after power loss.
- Reload the old log or wait for several batches first. A dead member may never
  acknowledge a batch that ends below the commitment.
- Send past an outstanding old SEND. The old peer already holds a slot; the
  final message can be skipped instead of using another one.
- End the wait for every member at the deadline. A peer that only lacks an
  operation slot has not yet been sent anything and can still get the notice.
