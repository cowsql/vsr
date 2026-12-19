# With `f = 0` a member that lost its state can install part of what it voted for

Kind: bug
Affects: `src/epochs.c`, `src/transition.c`

How it shows: under `VSR_DURABLE`, epoch 1 is {2, 3} with `f = 0`, its boundary is
op 3, and both members have committed through op 10. Member 3 loses its disk,
starts again with RECOVER and copies member 2's log. It crashes once its store has
entries 1 to 4 and starts from that store. Then it is NORMAL in view 0 with those 4
entries, though it has voted for 10.

Why it happens: a quorum recovery can't form with `f = 0`, so the member uses the
transfer of an epoch installation, which is enough only with the donor's whole log
(decisions/handoff-takes-any-donors-history). Its record says that it still owes a
recovery. On the restart `EPOCH_FENCE` asks `vsr_transition_epoch_recover`, which
refuses since `f = 0`, and then finds history through the boundary, committed and
stored. That suffices for a member that never voted in the epoch, and the stage
goes on to `EPOCH_CATCHUP` without a transfer. While the process runs the same
history isn't taken: `installs_own_history` in `src/transition.c` refuses it to a
member that owes a recovery.

A second way to the same state, read from the code and not tried: `epoch_peer` also
asks the full members of the previous group. One that the epoch removed holds the
history through the boundary and perhaps nothing after it, and took no part in what
the epoch committed. Its whole log is then only a part of what the member voted for.

What follows, read from the code: no committed entry is lost, since every quorum of
the epoch includes the other members. But a member that leads view 0 would propose
at positions that the others have committed, and a backup that gets a PREPARE with
another entry at such a position fails with `VSR_FAILURE_INVARIANT`.

What would close it: in `EPOCH_FENCE`, a current member that owes a recovery and
whose group has `f = 0` starts the transfer, whatever history it has, and takes only
another full member of the current group as its donor. The test
crashes the member at each step of its transfer and wants the donor's whole log each
time (`lost_member_needs_whole_log` in `tests/regression/donor_changes_view.c` cuts
the link at each step instead).
