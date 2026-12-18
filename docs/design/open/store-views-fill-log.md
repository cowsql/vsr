# Views fill the log of a member whose last entries aren't committed

Kind: bug
Affects: `src/transition.c`, `src/checkpoint.c`, `src/io/store.c`

Each view a member goes to stores a hard state. With nothing in the log above the
checkpoint, the slots behind the last record free, and the log never fills. But one
uncommitted entry keeps every slot from its own record on
(decisions/freeing-floor). Once the member has applied and checkpointed all that
it knows to be committed, nothing can free those slots until the entry is
settled.

Each hard state takes a `record` (`docs/design/io/store-room.md`, "The room for
entries"), one block with the usual limits. At room 0 the log takes no entry, but
hard states go on, out of the `reserve`. Of its 16 records two checkpoints may
take four, so it pays for about a dozen, less if a start or a recovery took some.
After those they take what the worst cases counted too much. The STORE that finds no slot completes `FAILED`, and the member
fails with `VSR_FAILURE_STORAGE` though its disk works. Every later start
recovers the same log, and the first record that needs a slot fails it again.
Only an operator who moves the log away ends that.

A member cut off from its group doesn't get there: it goes at most one view
past the last view a quorum called for, and stores that one
(decisions/view-called-by-quorum). Views go on only while a quorum calls for
them, as when a member that can't read keeps the view changes failing
(open/store-failing-read-churns-views).

**Two short members that need each other**: the only two able to work, each with a
full log and uncommitted entries, one of them without an entry that the other
holds. A member that catches up is `NORMAL`, and acknowledges, only with every
entry that the primary had when the view began. Without room for one it waits for
the source to commit something (decisions/full-log-takes-a-checkpoint), and the
source needs this very member for that. So neither commits or checkpoints.

It takes views that a quorum keeps calling for and none wins, a record each,
as when the third member hears the calls but can't read its disk
(open/store-failing-read-churns-views). `tests/integration/full_disk.c` doesn't
reach it: in `reads` the member that can't read hears the calls, but once the
third member is back the two others are `NORMAL` in one view and serve.

With a steady view the two stay so without failing, and answer nothing until the
third member can take entries. That was run in the core's in-memory host only, in
both durability modes: for 40 view timeouts nothing was committed, stored or failed,
and once the third member was back the entry was committed. No test keeps that.

A NORMAL state with the part of the entries that fits is no way out for the
second case. A quorum of an earlier view may have committed one of the others, and
the shorter log, of the later view, would win the next election.

To close it, one of:

- don't store a view that the last one stored already excludes;
- let a hard state replace the one before it without a new record;
- store the uncommitted entries again at the end of the log, TRUNCATE and APPEND
  in one STORE, so that the slots behind them free. What a member may hold
  uncommitted has to fit what the store keeps back.

The first two leave two short members waiting. The third gives them room.
