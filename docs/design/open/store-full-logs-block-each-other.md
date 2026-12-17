# Two members whose logs are full of open entries wait for each other

Kind: bug
Affects: `src/transition.c`, `src/checkpoint.c`, `src/io/store.c`

A backup or a member that catches up becomes `NORMAL` in a view only with every
entry that the primary had when the view began, and until then it acknowledges
none. Without room for one of them it waits for the source to commit something,
so that it can take a checkpoint (decisions/full-log-takes-a-checkpoint, "A
transfer that doesn't fit and has nothing to replay or capture"). If the source
needs this very member to commit, both wait.

In a group of three with one member away or stuck:

- the primary has applied and checkpointed all that is committed, and holds a few
  entries more; the first of them keeps every slot of its log;
- the other has the same checkpoint and the first of those entries, or none, and
  its log has no room for the next.

With a steady view nothing commits and nobody fails. The group answers no request
until the third member can take entries. It was followed in the core's in-memory
host.

With views that go on changing, each costs both a hard state, which comes out of
the store's reserve, and then one of them fails with `VSR_FAILURE_STORAGE` though
its disk works. `tests/integration/full_disk.c` (`reads`) has a third member that
keeps the views changing (open/store-failing-read-churns-views). It runs that
without requests, so that no entry is open.

A NORMAL state with the part of the entries that fits is no way out: one of the
others may be committed by a quorum of an earlier view, and the shorter log, of
the later view, would win the next election.

To close it: let a member that has nothing left to apply or capture store its
open entries again at the end of its log, TRUNCATE and APPEND in one STORE, so
that the slots behind them free. What it may hold uncommitted has to fit what the
store keeps back.
