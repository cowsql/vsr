# A member that joins a later restart number compares before it drops anything

Governs: `src/transition.c`, `src/checkpoint.c`

A member whose history is of an earlier restart number than the one it joins counts
nothing it holds as committed. It goes back to a base that the new history vouches for: its
own checkpoint, else the new history's, else the empty state. It stores that base with a
RESTORE, whose hard state lowers the commitment to the base's op. The log above the base
stays where it continues it, and is then compared like the suffix of any transfer
(docs/protocol-restart.md "Members that join a later number").

A RESTORE may therefore name a checkpoint below the beginning of the log, or no checkpoint
at all. If that leaves a gap before the log's beginning, the old log goes with the base.

Why:

- The member may hold committed operations that the group lost. No rule tells which without
  a comparison.
- After a power cut every member but the leader joins. If each dropped its data first, the
  leader would be the only copy until the first transfer ended, and each would fetch a whole
  image although its own data is right.
- The client table can't be compared entry by entry, and one left over from before would
  answer a request whose operation is gone. A RESTORE replaces it with the base's table.
- One rule for where the commitment may go back, a RESTORE in a later number, is easy to
  check in the store and in the tests.

Rejected:

- **Dropping everything at once.** It is simpler, and it is what a member that lost its
  store does. The two reasons above are against it.
- **A change of its own that empties a store.** RESTORE already replaces the base, the
  client table and the log's beginning in one transaction.
- **Lowering the commitment to the survived position.** It is right only for a member whose
  history is of the number just before. The base is right for all, and the replay has to
  start there anyway.
