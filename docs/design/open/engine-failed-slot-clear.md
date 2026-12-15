# A failed slot clear leaves its file registered

Kind: gap
Affects: `src/io/engine.c`

The engine empties a file slot it gives back (`vsr_io_engine_slot_clear`,
decisions/link-descriptor-takeover) with a `FILES_UPDATE` of -1 from its
next prepare. Callers are the snapshot module's dropped slots, the log's
slot at detach, and a failed link takeover. `vsr_io_engine_files_complete`
returns the slot to the free list whatever the result. If the clear failed,
the registered table still holds the file. The engine cannot reach it, but
it is not closed either. It stays registered until the next install into
that slot replaces it, or until the ring goes.

Retrying a failed clear before freeing the slot would close it. So would
recording the slot as dirty, so the next allocation clears it first.
