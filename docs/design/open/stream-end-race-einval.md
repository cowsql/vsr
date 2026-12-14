# STREAM_WRITE or STREAM_CLOSE racing an unread STREAM_END is EINVAL

Kind: gap
Affects: `src/io/stream.c`, `include/vsr-io.h`

The engine frees a lost source right after it emits the STREAM_END op. CLOSE
is OK only until that op (decisions/stream-early-ends). A STREAM_WRITE or
STREAM_CLOSE that the caller submits while the STREAM_END still sits unread
in the forwarded ring therefore finds no stream (`stream_resolve`) and is
EINVAL. `vsr-io.h` warns that such a call may be EINVAL. A caller must treat
EINVAL as benign for a stream whose STREAM_END it has not yet consumed.

To close it: keep the stream until its STREAM_END op is dequeued. That
needs the forwarded ring to report dequeues.
