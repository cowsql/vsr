# A replay keeps the results that the store holds

Governs: `src/protocol.c`, `src/checkpoint.c`, `src/io/store.c`, `include/vsr.h`

A recovered row says through which op the store holds the client records
(`clients_through`). Results up to there, and up to the recovered commitment,
count as stored when the replay reaches them, and no STORE is issued for a batch
whose records all lie below. A batch that is covered in part is stored whole. A
store that doesn't know says 0, and every result is stored again.

A RESTORE sets the mark back to the restored checkpoint's op, since it drops the
records above. So a recovery that selects the checkpoint which the store has as
its base already, with its image held and on media and the role unchanged, issues
no RESTORE. It only has the application install the image.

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
- The RESTORE of a base the store has is the one change of such a recovery that
  would lose the records. What it stands for is there: the base, and a commitment
  at or above its op.

Rejected:

- Skipping the CLIENTS change of every APPLY that carries the replay flag. A crash
  can come between the commitment's STORE and the results', and those results
  would be lost.
- Comparing each result with the stored record first. It costs a load for every
  client of the batch.
- Taking the recovered commitment as the mark. It can be ahead of the results.
