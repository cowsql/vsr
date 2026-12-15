# A STORE that needs a slot fails while a capture keeps one

Kind: bug
Affects: `src/io/store.c`

decisions/freeing-floor says a STORE that needs a slot holds while a slot
is `FREEING` or `FLUSHING` or a floor term waits for the media, and fails
`FAILED` only when nothing can free. `store_pack` fails it whenever no
growth is possible or under way, `segment_freeing` is false and
`reclaim_pending` is false. Two holds that end on their own count in
neither:

- `capture_floor`: a capture still copying log records keeps their slots
  until `capture_end`. For a completed record at or below the client
  base, no other term keeps its slot.
- `segment_loading`: a queued LOAD still reads from the slot.

`vsr_io_store_free_segments` skips such a slot, so with every slot in the
file and `max_segments` reached the STORE completes `FAILED` and the
store fences, which fences the replica. Yet `capture_end` drains the held
STOREs ("a STORE held for a slot may free one now"), and so does a load's
completion, which shows the hold was meant to wait.

How it shows: a capture that copies an old client record from the log
while the log fills its last slot. No test drives it.

To close it: count an active `capture_floor` and a queued load on a
sealed slot as "something can free" in `store_pack`, so the STORE holds
until `capture_end` or the load's completion drains it, and add a unit
case of a full file with a capture in progress.
