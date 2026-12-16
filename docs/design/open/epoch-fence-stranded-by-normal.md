# Entering NORMAL while a later epoch waits for its fence strands it

Kind: bug
Affects: `src/epochs.c`

Replay: `./tests/fuzzy/cluster 170 1 600 quiet 160`, which fails H6.

How it shows: a NORMAL member sends a message that needs a NORMAL record
while its stored state is RECOVERING. In seed 170 a view change completes in
epoch 1 while the fence for epoch 2 is outstanding, and the member, now the
primary, sends START_VIEW. The check stops the run there, so no run shows
how the member fares afterwards. The rest of this record follows from the
code.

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
  The fence's record, RECOVERING, was issued last and is the one that stays.
- That calls `vsr_epochs_normal`. Because the phase is `STEADY`, it sets
  the stage to `EPOCH_IDLE`. It leaves `pending` set and the guard held.

Nothing then consumes the descriptor. The `EPOCH_NEW_FENCE` stage never runs
again. Every later START_EPOCH or NEW_EPOCH whose boundary is ahead is
dropped by the `e->pending != NULL` check. The replica stays `NORMAL` in
epoch `E` while the group has moved on. The checkpoint guard keeps it from
dropping images and, for a witness, from trimming and from publishing a
remote anchor. The replica can still
leave this state by committing its own epoch's boundary, which calls
`arm`, or by restarting. A restart finds RECOVERING and recovers from a
quorum, so a committed write isn't lost. Epoch 0 is not affected, because
`vsr_epochs_normal` returns early there and the stage stays
`EPOCH_NEW_FENCE`.

An `INSTALLED` epoch has a milder form. If the replica is locally installed,
`vsr_epochs_normal` moves the stage to `EPOCH_INSTALLED`, still with
`pending` set. `STEADY` later releases the guard, but `pending` stays set,
so later descriptors are still dropped.

What would close it: `vsr_epochs_normal` keeps a pending fence, or a round
that completes while one is pending doesn't enter NORMAL. The regression test
completes a view change while a later epoch's fence is outstanding.
