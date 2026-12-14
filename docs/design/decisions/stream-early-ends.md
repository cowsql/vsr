# How a stream ends early, with which status, and what the caller may still call

Governs: `src/io/stream.c`, `src/io/stream.h`, `include/vsr-io.h`, `src/io/engine.c`, `src/io/engine.h`, `tests/integration/streams.c`, `tests/lib/io_world.c`, `tests/unit/engine.c`, `tests/unit/stream.c`
Formerly: 97, 101, 102

Ends the engine decides:

- Link loss ends a stream with `RETRY` on both sides. A stream already
  ending keeps its status, unless it is a source whose END frame has not
  reached the kernel (`sent_offset`).
- A stream whose link the link module's shutdown closes
  (`io->links.closing`) ends `CANCELLED`, like one the stream shutdown
  ends. The peer sees a loss and reports `RETRY`. So `vsr_io_close` may
  shut the links and the streams down in either order.
- Shutdown ends every stream `CANCELLED`, by the same rule: a stream
  already ending keeps its status unless it is a source whose END frame
  has not reached the kernel. `vsr_io_close` completes once
  `streams.active` is zero.
- A source's read error, or a file that ends inside the range, sends
  END(`FAILED`) after the chunks the link took.
- A frame the stream's state refuses closes the link `-EPROTO`, counts in
  `frames_rejected`, and ends the refusing side `FAILED`. Refused frames
  are a chunk or an end at the source, a second request, a request at the
  requester, a chunk at the wrong offset, and a malformed body. A frame of
  another kind (a HELLO or a MESSAGE) on an established stream link is the
  link module's to refuse: it closes the link `-EPROTO` and counts it, and
  the stream ends as for a link loss.
- An END frame whose byte count differs from the bytes the requester took
  ends the requester `FAILED`, with no protocol error.
- A request frame beyond the link's frame limit closes the link
  `-EMSGSIZE` and ends the requester `FAILED`
  (open/stream-request-frame-limit).
- A refused SERVE (any status but `OK`) sends END(`RETRY`). No END op
  follows a stream the caller never accepted. A library request the
  snapshot module refuses sends END with the module's status.
- The inactivity timer (decisions/stream-inactivity-timeout) is re-armed
  at the dial's `link_up`, a frame received or queued, send progress (each
  `sent`), a read completion before the source aborts, and a caller call:
  open, write, close of an OPEN stream, a SERVE completion while SERVING,
  or a DATA completion while REQUESTED. A `handshake_timeout_ns` of zero
  disarms it. A requester that waits for its caller's DATA completions
  after END is untimed.

What the caller may call:

- STREAM_CLOSE is `OK` once per accepted source stream: while it is OPEN,
  and after the engine ended it under the caller (loss, timeout, shutdown,
  a file read failure) until its END op is emitted, when the close changes
  nothing.
- STREAM_CLOSE is `EINVAL` after the caller's own close or refusal, once
  the END op went out, and for a status outside `enum vsr_io_status`.
- STREAM_WRITE is `EINVAL` once the stream is not OPEN.

Why:

- The requester learns of a permanent source-side failure only through an
  END frame. A status decided before a loss must not turn into `RETRY` when
  the END was already on the wire.
- A caller that never completes its DATA ops holds pinned slabs, which no
  timer may free.
- `vsr-io.h` says `CANCELLED` when the engine closes. The engine shuts the
  links down first, so with a link close read as a loss every stream of a
  closing engine ended `RETRY`.
- The caller learns of an end the engine decided only from the END op, so
  its CLOSE races that op. A read failure is such an end like a loss, and
  `vsr.h` reserves `EINVAL` for a broken call.
- The END frame's decoder refuses a status outside the enum, which failed
  the transfer at the peer as a protocol error, so the close refuses it.

Rejected:

- `RETRY` for every early end: hides a permanent source failure.
- Closing the link on a read error without an END: the requester could
  not tell the failure from a loss.
- Timing the caller's DATA completions: a timer would free pinned slabs.
- Mandating streams-first shutdown in the engine: a silent trap for the
  engine's author.
- Passing the close reason through `link_lost`.
- `EINVAL` for every close after an engine-decided end: the close races
  the END op.
- Taking a WRITE after a loss with an immediate WRITTEN: a WRITE still
  races the END op once the stream is freed, so the caller must tolerate
  `EINVAL` there anyway.
