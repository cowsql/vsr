# A group made only of learners that missed the last epoch never starts

Kind: question
Affects: `src/epochs.c`, `tests/fuzzy/scenario.c`

Replay: `./tests/fuzzy/cluster 40 1 600 quiet 160`, which fails S6.

How it shows: epoch 2 is the disjoint group {6, 7, 8, 9}. All four joined as learners
in epoch 0, {1, 2, 3}, and still know only that. Epoch 1 is {4, 5}, whose boundary into
epoch 2 is committed. The new members stay WARMING in epoch 0, and 4 and 5 stay
TRANSITIONING, waiting for their promises. No replica takes writes any more.

Why it happens: 4 and 5 send START_EPOCH to the new members. These take a later epoch
only from a member of their configuration or of their seed, and neither names 4 or 5:
the members of epoch 0 retired after the first handoff. Starting a new member again with
the current group as its seed (decisions/restarted-replica-asks-its-seed) doesn't help.
That seed is {6, 7, 8, 9}, and none of them knows of epoch 2 either. The only replicas
that could tell them are in the group before.

The scheduler proposes a learner that is WARMING with a STEADY epoch, whichever epoch
that is (`warmed` in `tests/fuzzy/scenario.c`). `docs/vsr-api.md` doesn't say that a
learner must have followed the group to the proposing epoch before a RECONFIGURE names
it.

What would close it: either the contract lets a RECONFIGURE name only learners that are
in the epoch it ends, at least as many as the new group needs to start, and the scheduler
proposes no other; or the host seeds a restart with members of the previous group too
until the handoff is done.
