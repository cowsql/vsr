# The views of a member cut off from its group fill its log

Kind: bug
Affects: `src/transition.c`, `src/io/store.c`

A backup that hears no primary goes to the next view at each view timeout and
stores a hard state for it. If its log has nothing above the checkpoint, the slots
behind the last record free, and the log never fills. But one entry that it
can't learn to be committed keeps every slot from its own record on
(decisions/freeing-floor). Nothing else can free them: the member has applied all
that it knows to be committed, so after one checkpoint there is nothing left to
capture.

Each hard state takes one `record` (`docs/design/io/store-room.md`, "The room
for entries"), a block with the usual limits. The log takes no entry
once its room is 0, but the hard states go on out of the `reserve`, then out of
whatever else is left. The STORE that finds no slot completes `FAILED`, and the
member fails with `VSR_FAILURE_STORAGE` (decisions/freeing-floor). A start
doesn't help: it recovers the same log, and the next view fails it again. If the
group is back in reach before that, the entry is settled, and the log frees.

With the recommended segments of 64 MiB and blocks of 4 KiB that is 16,384 views for
each segment. It was followed in the core's in-memory host on a small log: one
record a view, one checkpoint on the way, then none.

A witness that is cut off does the same. Any entry above its checkpoint keeps the
slots, committed or not, since it takes no checkpoint of its own.

To close it: don't store a view that the last one stored already excludes, or let
a hard state replace the one before it without a new record. Storing the open
entries again at the end of the log would free the slots too.
