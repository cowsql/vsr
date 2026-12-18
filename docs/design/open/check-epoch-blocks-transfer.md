# A CHECK_EPOCH past the boundary keeps a transfer from ending

Kind: bug
Affects: `src/epochs.c`, `src/transition.c`

Replay: `./tests/fuzzy/cluster 117 1 600 quiet 160`, which fails S6.

How it shows: a learner or a member that copies the history into epoch `E`
stays in phase TRANSFERRING. It has the whole log, sends nothing, and
doesn't apply the last entries.

Why it happens: the copied log holds, past the boundary, a committed
CHECK_EPOCH for `E`. The transfer's last phase (`replay_phase`) waits until
every committed entry is applied. `vsr_epochs_apply_allowed` refuses that
entry until the epoch is STEADY here, which needs the epoch installed, which
waits for the transfer to end (`vsr_transition_busy`).

A restart meets the same wait in `boot_restore_poll`: a replica whose store
holds such a log in phase TRANSFERRING stays STARTING (node 9 of seed 678 at
profile 255).

It also costs room in the log. A recovery inside a handoff can't rely on its own
log to get past that entry, so it takes the group's newer checkpoint even when
its log holds the entry which that one closes with
(decisions/replay-keeps-stored-results). The RESTORE drops the client records
above the checkpoint and the replay stores them again. A member whose captures
failed for a while can fill its log by such a restart.

What would close it: inside a handoff, the last phase waits for the
boundary only, as it already does for a witness and a removed full member
(`applied_needed`). The regression test commits a CHECK_EPOCH for the new
epoch before the last member transfers.
