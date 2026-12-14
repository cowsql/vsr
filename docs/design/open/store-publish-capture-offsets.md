# A PUBLISH of the latest capture relies on no capture overlapping it

Kind: gap
Affects: `src/io/store.c`, `src/io/store.h`

The store applies a PUBLISH of the latest capture (`apply_publish`
calls `base_apply` with `BASE_FROM_CAPTURE`) with the offsets the capture
recorded in each entry (`capture_offset`). A capture started in the
meantime resets those offsets (`vsr_io_store_snapshot_clients`) and fills
them with the new file's. A PUBLISH of the previous capture packed
between the two would then take the new file's offsets for the base
file's. A capture that is abandoned (`vsr_io_store_capture_end` with a
zero id) leaves `last_capture` naming the previous one, whose offsets it
has already reset, so a PUBLISH of that one would take unset or partial
offsets. The core captures one
checkpoint at a time and publishes it before it starts the next
(`checkpoint->stage` in `src/checkpoint.c`), so the overlap does not
arise. A wrong offset would fail the CLIENT load `CORRUPT`, since the
record's client is checked; it would not serve another client's record.

To close it: keep a staged offset set per capture, so that a PUBLISH
takes its own capture's offsets. This changes `src/io/store.h`.
