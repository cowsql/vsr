# A witness keeps one remote anchor and publishes it only between transitions

Governs: `src/checkpoint.c`

A witness retains at most one advertised checkpoint as its candidate remote
anchor: the smallest one beyond its published `checkpoint_op`. It
publishes that anchor, which compacts its log, only when the anchor is
committed, `f + 1` full members cover it, the epoch guard is clear, and no
transition is busy.

Why:

- One manifest at a time: the smallest newer candidate is the first that
  can become covered, and holding it does not pin one input payload graph
  for every member (the comment in `vsr_checkpoint_event`).
- Waiting for transitions: a transfer positions its fetch cursor against
  the prefix retained when the target was selected. Moving `log_begin`
  under it turns its next comparison into a LOAD of a trimmed entry, which
  latches `VSR_FAILURE_STORAGE` (the comment in `vsr_checkpoint_poll`).
  `tests/regression/transfer_anchor.c` reproduces it.

Rejected: retaining every member's advertised checkpoint, which pins one
payload graph per member; and publishing an anchor as soon as it is
covered, which trimmed under a running transfer.
