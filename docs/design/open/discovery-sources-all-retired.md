# A member that knows only retired members never finds its group

Kind: question
Affects: `src/transition.c`, `src/epochs.c`, `tests/fuzzy/scenario.c`

Replay: `./tests/fuzzy/cluster 625 1 600 quiet 160`, which fails S6.
Replay: `./tests/fuzzy/cluster 27 1 600 quiet 160`, which fails S6: member 8 of
epoch 2, {6, 8}, joined as a learner that knows epoch 0, {1, 2, 3, 4, 5}, and never
restarted. It stays WARMING in epoch 0: those five have all retired.

How it shows: a member of the current group stays WARMING in an earlier
epoch, mostly 0, and sends GET_STATE, without an answer, to members that have
all retired. The group itself is NORMAL and has sent it START_VIEW and COMMIT
all along.

Why it happens: a member that lost its state restarts with the seed it was
started with. One that lost nothing can be as far behind: the group of seed
27 admits a learner that still knows only epoch 0. Either one asks only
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
