# A replay keeps the results that the store holds

Governs: `src/protocol.c`, `src/checkpoint.c`, `src/transition.c`, `src/io/store.c`, `include/vsr.h`

A recovered row says through which op the store holds the client records
(`clients_through`). Results up to there, and up to the recovered commitment,
count as stored when the replay reaches them, and no STORE is issued for a batch
whose records all lie below. A batch that is covered in part is stored whole. A
store that doesn't know says 0, and every result is stored again.

A RESTORE sets the mark back to the restored checkpoint's op, since it drops the
records above. So a recovery that selects the checkpoint which the store has as
its base already, with its image held and on media and the role unchanged, issues
no RESTORE. It only has the application install the image.

A recovery doesn't select a newer checkpoint either when its own log does: when
it holds the very entry that the checkpoint closes with (op, view and epoch), and
the member's own checkpoint is held and on media, or it has none and its log
begins at op 1. It installs its own, or genesis, and replays its own log, at
any room. This holds for a full member whose role is unchanged, inside a handoff
too, unless an earlier round of the recovery stopped for lack of room with the
application held by a CHECK_EPOCH. Otherwise the recovery adopts the newer
checkpoint.

Why:

- The records of a replay are the ones the log has: the same ops were executed
  in the same order. Storing them again at each start fills a log that only a
  checkpoint frees, and a member that restarts often has none.
- The store has the answer at hand, because it rebuilds the client table before
  it answers the load. The core could only learn it by a load for every client.
- 0 is always safe. The records are stored again and nothing else changes, so a
  store can be right before it is thrifty.
- A whole batch for one that is covered in part costs one STORE for a start at
  most. Splitting it would need a second frontier inside a batch.
- A member whose captures failed for a while has an older checkpoint than its
  group. Restoring the group's would free the entries up to it and store the
  records above it again, up to two for each op, while the entries there keep
  their place. One restart would fill the log.
- Other transfers keep a prefix by the same entry
  (decisions/witness-recovers-after-full-members). A crash may have cost the
  member the end of its log, never the middle, so what lies below that entry is
  the history it closes.
- A handoff is no exception. A replay can't pass a CHECK_EPOCH before its epoch is
  STEADY, but a recovery there ends at the boundary and needn't get past it.
- One that lacks the room to end is the exception. Its log is full of that entry and
  later ones, its own checkpoint is as new as it can be, and it would choose the
  same each round. The group's newer checkpoint gets past the entry and frees them.
- The RESTORE of a base the store has is the one change of such a recovery that
  would lose the records. What it stands for is there: the base, and a commitment
  at or above its op.

Rejected:

- Keeping the own checkpoint only when the log is short of room. It needs two
  paths, and the host may report the room only after the choice.
- Skipping the CLIENTS change of every APPLY that carries the replay flag. A crash
  can come between the commitment's STORE and the results', and those results
  would be lost.
- Comparing each result with the stored record first. It costs a load for every
  client of the batch.
- Taking the recovered commitment as the mark. It can be ahead of the results.
