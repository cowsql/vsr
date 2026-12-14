# STREAM_CLOSE racing an unread STREAM_END is EINVAL

Kind: gap
Affects: `src/io/stream.c`, `include/vsr-io.h`

CLOSE is OK after an end the engine decided only until the stream's
STREAM_END op is emitted (decisions/stream-early-ends). Once it is, a lost,
timed-out or cancelled source is freed at once, so `stream_resolve` finds
no stream, and a source that lingers after a file read failure has
`ended` set. Either way a STREAM_CLOSE that the caller submits while the
STREAM_END still sits unread in the forwarded ring is EINVAL. `vsr-io.h`
warns that a CLOSE or WRITE racing a STREAM_END not yet polled may be
EINVAL. A caller must treat EINVAL as benign for a stream whose STREAM_END
it has not yet consumed.

STREAM_WRITE is not part of this gap: it is EINVAL as soon as the stream
is not OPEN, before its END op as well as after
(decisions/stream-early-ends).

To close it: keep the stream, and take its CLOSE, until its STREAM_END op
is dequeued. That needs the forwarded ring to report dequeues.
