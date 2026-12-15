# The requester closes a stream's link first; the source lingers until then

Governs: `src/io/stream.c`, `src/io/engine.h`, `tests/integration/streams.c`, `tests/unit/stream.c`
Formerly: 96

The requester closes its link at the END frame. The source emits its END
op once its END frame is notified (or its link is gone), and none for a
stream the caller never accepted. It then lingers on the link until the
requester's close (EOF) reaches it, the inactivity timer closes it
(decisions/stream-inactivity-timeout), or the engine shuts down.

Why: The link module discards the frames it holds when a link reads EOF.
A source that closed first would cut the tail of a transfer whose requester
is blocked on its window, with the last chunks and the END still held in
its link. With the requester closing first, nothing it has not consumed is
ever cut.

Rejected: Draining held frames at EOF in the link module, and the
requester closing only after its last DATA completion. The requester
closing at the END frame already cuts nothing, and leaves the link
module's EOF rule as it is.
