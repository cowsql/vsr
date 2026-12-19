# A committed next boundary completes the current handoff

Governs: `src/epochs.c`

A replica may commit the next epoch's RECONFIGURE entry while its own phase
in the current epoch is not yet `STEADY`. If so, it takes that commit as
proof that the current handoff is complete, in place of the EPOCH_STARTED
promises it is still missing. `vsr_epochs_committed` acts on it in one of
two ways:

- A member takes its role in the current membership at once. A member or
  a learner then enters the next epoch.
- A removed donor sets `successor` and stays where it is. Once it is
  installed, its `EPOCH_INSTALLED` stage writes `STEADY` without the
  promise quorum and the donor retires. `successor` is not persisted;
  after a restart, the replayed commit notification sets it again while
  the entry is still in the log.

Why:

- A primary admits RECONFIGURE only in a `STEADY` phase. Otherwise it
  replies `BUSY` (`src/protocol.c`). So the next boundary exists only
  because a primary of the current epoch had already collected the
  promise quorum.
- A backup can commit that boundary before it has the promises. Promise
  collection is independent of the view, and a transfer can copy the
  boundary from a donor whose own notification lags.
- Once peers enter the next epoch they no longer give the earlier one's
  promises. They answer its START_EPOCH with NEW_EPOCH
  (decisions/left-out-member-retires). That ends the wait too, but a replica
  that holds the next boundary needn't ask.
- A removed donor belongs to no later group. This evidence lets it retire
  without following that group.

The contract states the rule in docs/protocol.md "Epoch handoff and
witnesses". The comment in `vsr_epochs_committed` gives the same reasons.

Rejected:

- Requiring `STEADY` before a commit notification of the next boundary,
  and latching `VSR_FAILURE_INVARIANT` otherwise. That fences a correct
  backup whose promises were lost
  (`tests/regression/next_epoch_before_steady.c`).
- Waiting for the outstanding promises before entering the next epoch. The
  peers that owe them have moved on and answer a START_EPOCH of the earlier
  epoch only with NEW_EPOCH.
