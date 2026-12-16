# A witness keeps one remote anchor and publishes it only between transitions

Governs: `src/checkpoint.c`

A witness retains at most one advertised checkpoint as its candidate remote
anchor: one beyond its published `checkpoint_op`, from a full member of
the current epoch, whose payload fits beside the capture baseline. It
replaces that anchor only with a smaller one, and drops it when
`current.epoch` changes or when a PUBLISH or a RESTORE moves
`checkpoint_op` to or past it, so a held anchor is always beyond
`checkpoint_op`. It publishes the anchor, which compacts its log, only
when the anchor is committed, covered by `f + 1` full members, the epoch
guard is clear, and no transition is busy. When the host has no room for another
entry, a round that has selected nothing doesn't hold it back: only a target or a
boot restore does.

Why:

- One manifest at a time: the smallest newer candidate is the first that
  can become covered, and holding it does not pin one input payload graph
  for every member (the comment in `vsr_checkpoint_event`).
- Waiting for transitions: a transfer positions its fetch cursor against
  the prefix retained when the target was selected. Moving `log_begin`
  under it turns its next comparison into a LOAD of a trimmed entry, which
  latches `VSR_FAILURE_STORAGE` (the comment in `vsr_checkpoint_poll`).
  `tests/regression/transfer_anchor.c` reproduces it.
- Not waiting for a round when short: a witness whose log is full and committed
  can neither store what a transfer brings nor adopt a checkpoint it already
  covers, so it goes from round to round. A round without a target has no cursor
  yet, and an offer already made keeps its own revision.
  `tests/integration/full_log.c` (`witness_transfer`) reproduces it.
- Dropping an anchor `checkpoint_op` has reached: it can no longer be
  published, and a larger advertisement never replaces it, so the witness
  would stop trimming. `tests/regression/witness_stale_anchor.c`
  reproduces it.

Rejected: retaining every member's advertised checkpoint, which pins one
payload graph per member; and publishing an anchor as soon as it is
covered, which trimmed under a running transfer.
