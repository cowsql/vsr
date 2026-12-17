# A member that stores without any checkpoint can still fill its log

Kind: bug
Affects: `src/io/store.c`

Found by reading the code; no test keeps it.

A STORE that needs a slot when nothing can free and `max_segments` is reached
completes `FAILED`, which fails the replica with `VSR_FAILURE_STORAGE`
(decisions/freeing-floor). A crash or a stop doesn't help: the log is valid, so
each start recovers it, and the first record that needs a slot fails it again.
Only an operator who moves the log away ends this.

The store keeps room for two checkpoints and for the records of a start or a few
view changes between them (decisions/log-room), takes no entry beyond that, and a
full replica without room checkpoints in any state
(decisions/full-log-takes-a-checkpoint). Entries, results, commitments and
restarts therefore don't fill the log. What is kept back still runs out when a
member stores record after record and has nothing to checkpoint:

- **A member cut off from its group**, whose log is full of entries that it can't
  learn to be committed. It applies none of them, so it captures nothing, and
  each view it tries to lead costs a hard state. About a dozen views in a row use
  up the reserve.
- **A witness**, which has no application to capture, in a group whose full
  members take no checkpoint for as long. Its log may be smaller than theirs, and
  full earlier.

To close it: don't store a view that the last one stored already excludes, or let
a hard state replace the one before it without a new record.
