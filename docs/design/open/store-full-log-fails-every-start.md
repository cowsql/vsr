# A log that fills between two checkpoints fails every later start

Kind: bug
Affects: `src/io/store.c`

A STORE that needs a slot when nothing can free and `max_segments` is
reached completes `FAILED`, which fails the replica with
`VSR_FAILURE_STORAGE` (decisions/freeing-floor). A crash or a stop doesn't
help. The log is valid, so a start neither refuses it nor sets it aside as
damage. It recovers it, and the first record that needs a slot finds none and
fails it again: a replicated start stores RECOVERING and NORMAL, and a durable
one the next hard state or request. Only an operator who moves the log away ends
this.

Only a checkpoint lets slots free: the entries and the CLIENTS changes above
the last one keep theirs. What a member stores between two checkpoints fills the
log when there is much of it and the next checkpoint doesn't come:

- The requests themselves, with their entries, results and commitments, when
  nothing asks for a checkpoint or CAPTURE keeps failing.
- Hard states that do change, such as the views of a group that can't elect.
- Two records for each replicated start, which a member that restarts often
  adds up.

A start or a failing recovery that changes nothing doesn't add to it
(decisions/unchanged-hard-state-not-stored,
decisions/replay-keeps-stored-results): a durable start with nothing new stores
no record, and a member whose donor refuses each of its fetches stores one
RECOVERING record in all.

No test of the suite fills the I/O layer's log between two checkpoints.

The core takes a checkpoint once its host reports that the log has room for no
more entries, at a start or in a transfer too
(decisions/full-log-takes-a-checkpoint), and takes none past that room
(decisions/host-reports-room). This host reports no room.

To close it: keep back what a checkpoint and a start store, and report the rest
to the core as room.
