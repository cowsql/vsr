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

There are two ways there.

**A member cut off from its group** with an uncommitted entry. It hears no
primary and goes to the next view at each view timeout. With segments of 64 MiB
and blocks of 4 KiB each segment takes 16,384 views. A reading of the code and a run in
the core's in-memory host agree: one record a view, one checkpoint on the way,
then none. If the group is back in reach before the log is full, the entry is
settled and the log frees. A witness does the same with any entry above its
checkpoint, committed or not, since it takes no checkpoint of its own.

**Two short members that need each other**: the only two able to work, each with a
full log and uncommitted entries, one of them without an entry that the other
holds. A member that catches up is `NORMAL`, and acknowledges, only with every
entry that the primary had when the view began. Without room for one it waits for
the source to commit something (decisions/full-log-takes-a-checkpoint), and the
source needs this very member for that. So neither commits or checkpoints.

`tests/integration/full_disk.c` shows it: `reads` with requests, where the third
member can't read its disk and keeps the views changing
(open/store-failing-read-churns-views). With `IOW_TEST=reads IOW_VIEWS=402`,
durable with fdatasync and seed 0, logs of 3 segments of 34,304 bytes and blocks
of 512 bytes:

- both have applied, committed and checkpointed op 156, and have room 0;
- one holds the entries 157 to 161, the other 157 to 162;
- that begins at view 170, with one or two records a view. At view 293 the second
  one fails.

By default the test stops after 50 views, before that.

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
