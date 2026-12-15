# Entering NORMAL while a later epoch waits for its fence strands it

Kind: bug
Affects: `src/epochs.c`

This was found by reading the code. No test reproduces it, and it is not
yet known whether a schedule reaches it.

The path:

- A replica in a `STEADY` epoch `E >= 1` learns of a later epoch whose
  boundary it lacks.
- `vsr_epochs_event` copies the descriptor into the pending slot, sets
  `EPOCH_NEW_FENCE`, sets the state to `RECOVERING` and takes the
  checkpoint guard.
- While the fence store is outstanding, a transition round that was
  already running completes. This can be a quorum recovery or view change
  (`normal_phase` in `src/transition.c`), or an application install
  completing in `src/protocol.c`. Either one calls `vsr_protocol_normal`.
- That calls `vsr_epochs_normal`. Because the phase is `STEADY`, it sets
  the stage to `EPOCH_IDLE`. It leaves `pending` set and the guard held.

Nothing then consumes the descriptor. The `EPOCH_NEW_FENCE` stage never runs
again. Every later START_EPOCH or NEW_EPOCH whose boundary is ahead is
dropped by the `e->pending != NULL` check. The replica stays `NORMAL` in
epoch `E` while the group has moved on. The checkpoint guard keeps it from
dropping images and, for a witness, from trimming and from publishing a
remote anchor. The replica can still
leave this state by committing its own epoch's boundary, which calls
`arm`, or by restarting, which rebuilds the module from zero. Epoch 0 is not
affected, because `vsr_epochs_normal` returns early there and the stage
stays `EPOCH_NEW_FENCE`.

An `INSTALLED` epoch has a milder form. If the replica is locally installed,
`vsr_epochs_normal` moves the stage to `EPOCH_INSTALLED`, still with
`pending` set. `STEADY` later releases the guard, but `pending` stays set,
so later descriptors are still dropped.

What would close it: a regression test that completes a recovery or view
change while a later epoch's fence is outstanding.

- If the test strands the replica, `vsr_epochs_normal` should keep a
  pending fence: leave the stage alone, or clear `pending` and release the
  guard. The test then stays as the regression.
- If the path cannot be reached, delete this record, and say why in the
  covering doc, `docs/design/core/epochs.md`.
