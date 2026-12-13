# STREAM_END and STREAM_WRITTEN end the caller's stream leases, with no RELEASE op

Governs: `src/io/stream.c`, `include/vsr-io.h`, `tests/unit/engine.c`
Formerly: io-design 94

The engine emits no RELEASE op for the lease of a STREAM_OPEN (the request
bytes) or of a STREAM_WRITE (the caller's buffers). The stream's STREAM_END
ends the first, and the write's STREAM_WRITTEN ends the second.

A WRITTEN is emitted for every queued write, in order, before the END. This
holds when the stream ends early too: the bytes are no longer read, whether
or not they were sent. A served library stream's writes are the snapshot
module's, and get no WRITTEN (decisions/snapshot-stream-hooks).

Why: The informational ops already mean "no longer read". A RELEASE op
needs a replica to route through, and the rails have none.

Rejected: RELEASE ops of kind CORE with a NULL replica: a routing path
with no replica, for what END and WRITTEN already say.
