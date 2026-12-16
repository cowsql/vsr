# A member that skips the epoch that removed it becomes a learner

Kind: bug
Affects: `src/epochs.c`

Replay: `./tests/fuzzy/cluster 515 1 600 quiet 160`, which fails S6. Seed 271
ends alike.

How it shows: a member that the group removed doesn't retire. It is WARMING
in the current epoch and follows the group as a learner for good.

Why it happens: `learner` in `src/epochs.c` is true for a replica that
neither the current nor the previous membership names. A member that missed
the epoch that removed it and learns a later one directly is in neither, so
it passes for a replica that joined and was never admitted.

What would close it: retire a replica that was a member of an epoch it knew
and that a later membership doesn't name, or let the contract say that such
a member stays a learner and have the scheduler accept it.
