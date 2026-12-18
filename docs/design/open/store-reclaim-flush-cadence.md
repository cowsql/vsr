# A RECLAIM far ahead of the SYNCs is flushed for only once the log has no room

Kind: gap
Affects: `src/io/store.c`

A RECLAIM takes effect only as far as the sequence on media; the rest
applies as flushes advance it (decisions/freeing-floor, `reclaim_apply`). In
FDATASYNC mode, a core that reclaims far ahead of its SYNCs therefore frees
little. The store requests a flush of its own for it in two cases only: while
the log has no room for an entry (`room_make`), and for a STORE held for a slot
or for versions. With some room left it waits for the next SYNC, or for the
write-behind in replicated mode.

This is correct, but the flush then comes when the traffic has stopped for it:
the core takes no entry until the slot is free and the room told.

To close it: flush ahead when a pending RECLAIM would free slots and free
slots run low, or batch RECLAIMs with the SYNCs that follow them. Either must
not cost a flush for each RECLAIM of a log with plenty of room.
