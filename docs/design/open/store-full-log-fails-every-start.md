# A log that fills between two checkpoints fails every later start

Kind: bug
Affects: `src/io/store.c`, `src/transition.c`

A STORE that needs a slot when nothing can free and `max_segments` is
reached completes `FAILED`, which fails the replica with
`VSR_FAILURE_STORAGE` (decisions/freeing-floor). A crash or a stop doesn't
help. The log is valid, so a start neither refuses it nor sets it aside as
damage. It recovers it, stores the first records of its own recovery, finds no
slot and fails again. Only an operator who moves the log away ends this.

Only a checkpoint lets slots free: the entries and the CLIENTS changes above
the last one keep theirs. Two ways to fill the log between two checkpoints
were seen in the I/O world, in both durability modes, with a log of 8
segments of 34 KiB:

- **Repeated restarts.** Each start replays the ops since the checkpoint and
  stores their CLIENTS changes again, besides its recovery's hard states.
  With about 45 ops since the checkpoint that is 24 records (durable) to 32
  (replicated) a start. The member failed between the 11th and the 16th
  restart, and at each of the 26 starts tried after that.
- **Recoveries that keep failing.** A member restarts with its log intact,
  behind the group's checkpoint, and its donor answers each fetch with
  `RETRY` or `FAILED`. `restart_selection` begins the next recovery at once,
  with no delay, and each stores a RECOVERING record. The CLIENTS changes above
  its base keep every slot. The log was full after 236 fetches (durable) and
  486 (replicated), and each of the four starts tried after that failed, though
  the donor served again. A member that lost its log has no CLIENTS change
  above its base and is safe from this (`test_donor_refuses` in
  `tests/integration/restart.c`).

No test of the suite drives either.

To close it: choose among these, one for each way at least.

- For the first: take a checkpoint at the start when the log is short of
  slots; set a full log aside and recover from the group, as for damage;
  or free the CLIENTS records that a later record of the same client
  supersedes.
- For the second: wait `retry_ns` after a recovery that failed, as
  `repeat_recovery` does for another case, and don't store a RECOVERING
  record that changes nothing. The second half needs care: `replay_phase`
  stores NORMAL while the status still says RECOVERING, so the status
  doesn't tell what the last stored record says.
