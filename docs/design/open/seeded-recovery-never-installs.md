# A member without a store that its seed names never installs its epoch

Kind: bug
Affects: `src/transition.c`, `src/epochs.c`

Replay: `./tests/fuzzy/iocluster 52 1 200 quiet 188`, which fails I6. Four of the
five members are NORMAL and STEADY in epoch 12 and answer every request; the fifth,
replica 15, is not.

How it shows: the member stays TRANSITIONING in phase TRANSFERRING for good. It has
the whole history, committed, applied and stored, nothing in flight and nothing it
waits for. It never votes, so the group has one member fewer than it counts.

Why it happens, read from the member's state in seed 52:

1. An epoch after 0 admitted the replica, which crashed before its store held
   anything. It starts again with RECOVER, no store, and a seed that is the current
   membership, which names it (`docs/vsr-api.md` "Initialization").
2. With no store and a seed past epoch 0, it discovers the group first
   (`uninitialized_hint`). `receive_discovery` takes the epoch's descriptor, sets
   its phase to TRANSFERRING and, since the replica is a member that owes a
   quorum recovery, calls `begin_recovery`.
3. The recovery completes. `replay_phase` sees a handoff, since the phase is
   TRANSFERRING, and leaves the installation to the epochs module.
4. That module was never told: `begin` and `vsr_epochs_recovered`, which arm it,
   run for a descriptor from a message or an entry and for one from the store.
   Its stage is still `EPOCH_IDLE`, in which only a learner starts an
   installation (`learner_installs`).

A START_EPOCH of the same epoch arms nothing either. By the code the next epoch
does, and every such restart ends alike until then.

`./tests/fuzzy/iocluster 6 1 200 quiet 1727` fails I6 the same way: replica 9
started with RECOVER, no store and the membership of epoch 9 as its seed, its
recovery ended, and the epochs module's stage is `EPOCH_IDLE`. No other run was
read.

What would close it: the discovery arms the epochs module as a recovered
TRANSFERRING configuration does, past the choice of `EPOCH_FENCE`, since the
recovery already runs. The regression test admits a member, starts it again with
no store and the current membership as its seed, and waits for it to be NORMAL.
