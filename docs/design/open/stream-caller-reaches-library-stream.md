# A caller's STREAM_WRITE or STREAM_CLOSE may name a library stream

Kind: bug
Affects: `src/io/stream.c`, `src/io/loop.c`

`vsr_io_submit` passes a caller's STREAM_WRITE and STREAM_CLOSE to
`vsr_io_streams_write` and `vsr_io_streams_close`. The snapshot module
feeds its served file through the same two calls. Neither call checks the
stream's owner. `stream_resolve` accepts any handle whose index and
generation name a live stream, and both are small numbers a caller can form
without having been given the handle.

A served library stream is OPEN from its request frame until the snapshot
module's file open completes, and only then gets the module's FILE write
and CLOSE. A caller event that names it in that window is taken:

- A caller's FILE write skips the engine-slot check, which applies only to
  caller streams (decisions/caller-file-slots), so it can stream one of the
  engine's own descriptors to the peer.
- A library stream gets no WRITTEN (decisions/stream-op-leases), so the
  caller's lease on that write never ends.
- A caller's CLOSE ends the stream with the caller's status. The module's
  own write and CLOSE are then EINVAL.

`vsr_io_streams_data_done` has the same gap for the DATA op ids of a
library requester stream (the clients half of SNAPSHOT_FETCH): a caller's
COMPLETE frees the unit, and the module's own completion is then EINVAL.

To close it: refuse a caller's WRITE, CLOSE and DATA completion on a
stream whose owner is `VSR_IO_STREAM_LIBRARY`, for example by passing the
caller's role from `vsr_io_submit`.
