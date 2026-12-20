# A stream link is dialed at once, owned by its stream and fed one frame at a time

Governs: `src/io/link.c`, `src/io/link.h`, `src/io/stream.c`
Formerly: 84

- `vsr_io_links_open_stream` dials at once, whatever the node's backoff.
  It is `EINVAL` for an unknown node, a caller-dialed node (no address) or
  the engine's own node, and while the engine is closing; `ELIMIT` without
  a free link entry.
- A stream dial's failure backs nothing off.
- A link bound to a stream (`link->stream`, set at open by the requester
  and at the request frame by the source's stream module) is exempt from
  the idle close.
- `vsr_io_streams_frame` returns whether it consumed the frame. False keeps
  the frame, which is retried at the next poll, and pauses the link's
  receive (decisions/paused-stream-receive).
- An established link calls `vsr_io_streams_sent` at send release and at
  a zero-copy result that does not close the link.
- `vsr_io_links_send_frame` takes the body header and the payload vectors
  with the CRC over them, pads from the send slab and extends the CRC. It
  is `EBUSY` while a send is in flight or the link's entries, budget,
  vectors or ring are full (decisions/send-build-ring).

Why: the stream module owns its link's lifetime and has its own inactivity
timer (decisions/stream-inactivity-timeout). A window without a free unit
needs the same retry as a replica without a free region. A send result
frees the vectors for the next build. A zero-copy send still pins its
bytes until the NOTIF; a plain send releases at its result.

Rejected: idle-closing stream links, which would cut a stream its own timer
still covers; a per-link frame queue, where the stream module's retry
already holds the frame; the link computing payload CRCs, which the stream
module computes over the payload it owns.
