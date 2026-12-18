# The store keeps room for a checkpoint in the log, and reports the rest

Governs: `src/io/store.c`, `src/io/store.h`, `src/io/codec.c`, `include/vsr-io.h`, `tests/integration/log_room.c`

The store counts what the log surely takes, less what it still owes, and tells
the core how many entries of the largest size the difference holds
(decisions/host-reports-room). [store-room.md](../io/store-room.md) has the
arithmetic.

- **The reserve** is 16 records and two manifests: two checkpoints, a PUBLISH and
  a TRIM each, and the hard states of a start, a recovery or a few view changes
  between them. Records without an entry are never held back: it is theirs.
- **An entry is paid for whole when it is accepted**, with the commitment and the
  result that follow and a second record of itself, at the largest size, in whole
  blocks. The second record pays for storing it again if nobody commits it
  (decisions/uncommitted-tail-moves).
- **The open ops are bounded** by what the allocated slots but one take after the
  reserve, so that a moved tail always leaves room behind it.
- **Only slots that exist count**, free or on their way to it. One that only a
  growth would add doesn't: the disk may be full.
- **The growth comes ahead**, when less than one slot and one entry is left.
- **A log that can't take one entry next to the reserve after a checkpoint is
  refused at the attach**, before any file is touched.
- **A log without room frees slots at every poll** and asks for the flush that
  one waits for (decisions/freeing-floor).
- **A number is given again after every STORE**, even the same one: the core took
  that STORE off its own.

Why:

- A log that is full can't take the checkpoint that would empty it, and then
  neither the running replica nor any later start can go on.
- Two checkpoints, because the first may free nothing: entries past it hold the
  log, and the core takes one more once they are applied
  (decisions/full-log-takes-a-checkpoint).
- Worst cases cost a checkpoint that comes a little early. An average would be
  wrong for a log of the largest records, and the replica would fail.
- A tail that nobody commits frees its slots only by moving to the log's end. Its
  copies must fit in the slots the rest of the log leaves, wherever the current
  segment stands.
- A slot loses its tail to a record that doesn't fit, by less than the largest
  record. Counted slot by slot, the number holds however the records fall.
- A growth takes as long as the disk does. Asked for only when a STORE needs the
  slot, it stops the traffic each time; a disk without space would stop it for
  good, although a checkpoint would do.

Rejected:

- A reserve that the store enforces by holding STOREs back. STOREs are packed in
  sequence order, so the one held would hold the PUBLISH behind it too.
- Counting the slots a growth may add. With a full disk the core would accept
  entries that have no place.
- Keeping room for a RESTORE that goes below results already stored. It raises
  what the log owes at once by more than it frees, whatever was kept back. The
  core issues none.
- Failing the attach only for a log that can't hold the reserve. The core would
  get room for no entry, ever, and the replica would wait without a reason.
- Freeing slots without a STORE only at room 0. It costs nothing at any room, and
  one rule is simpler. The flush has a cost, so it is asked for only at 0.
- Reporting 0 from a fenced store. The core would wait for room, and the reason
  that its next STORE carries would come late or never.
