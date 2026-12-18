# A member that knows only retired members never finds its group

Kind: question
Affects: `src/transition.c`, `src/epochs.c`, `tests/fuzzy/scenario.c`

Replay: `./tests/fuzzy/cluster 625 1 600 quiet 160`, which fails S6.
Replay: `./tests/fuzzy/iocluster 103 1 200 quiet 188`, which fails I6: replica 10,
a learner that knows epoch 4, {1, 2, 6}, is down when epoch 5 that admits it is
committed, and starts again in epoch 10, {10, 11, 14}. It stays WARMING in epoch 4:
replicas 1 and 6 are gone, and 2 has retired.

How it shows: a member of the current group stays WARMING in an earlier
epoch, mostly 0, and sends GET_STATE, without an answer, to members that have
all retired. The group itself is NORMAL and has sent it START_VIEW and COMMIT
all along.

Why it happens: a member that lost its state restarts with the seed it was
started with. One that lost nothing can be as far behind: in seed 2025
the group admits a learner that still knows only epoch 1. Either one asks only
the members that seed names, and takes a later epoch only from a member of
its seed or its current membership. After a disjoint handoff, or enough
single changes, all of them have retired, and a retired member doesn't
answer. The current members' messages are from senders it doesn't know. One
that waits TRANSFERRING for the history of an epoch whose group has since
retired is in the same position.

`docs/vsr-api.md` asks for "a discovery seed" at a RECOVER and doesn't say
how old it may be.

What would close it: either the contract says that the host gives a
restarted replica a seed that still names a live member, and admits only a
learner that follows the group, and the scheduler does both, or retired
members go on redirecting.
