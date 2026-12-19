# A durable member that restarts after the old epoch's fence owes a quorum recovery

Kind: bug
Affects: `src/transition.c`, `src/epochs.c`

How it shows: under `VSR_DURABLE`, a group of three with `f = 1` enters epoch 1.
Two members install it. The primary of view 0 dies, and the other one starts a view
change. The third member, which lacks the boundary, learns the epoch and crashes
after it stored the fence of epoch 0 and before it stored anything for epoch 1. It
starts again from its intact store and stays RECOVERING, and the group stops, though
only one member is dead.

Why it happens: `vsr_transition_epoch_fence` stores a RECOVERING record, which ends
the member's votes in the old epoch. The record says that no recovery is owed
(`recovery_owed` is 0). `vsr_transition_boot_loaded` starts a quorum recovery for
every RECOVERING record of a member, whatever that field says, and
`begin_recovery` then sets the debt. When the member learns epoch 1 again,
`vsr_transition_epoch_recover` restarts the recovery there, in place of the transfer
from one donor. A quorum recovery needs `n - f` answers from NORMAL members. The
one installed member alive is in VIEW_CHANGE, and needs this member's vote to get
out of it.

Without the second failure the recovery ends as soon as two other members are
NORMAL, so the restart only costs time.

What would close it: a restart from a RECOVERING record that owes nothing resumes the
handoff and doesn't start a quorum recovery. It must still cast no vote in the old
epoch, and it needs somebody to tell it the new one again. The test is
`crash_in_transfer` in `tests/regression/donor_changes_view.c` without the part that
skips this window.
