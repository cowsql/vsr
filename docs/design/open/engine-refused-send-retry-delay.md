# A refused SEND completes RETRY only after retry_ns

Kind: gap
Affects: `src/io/loop.c`, `src/io/engine.c`, `src/protocol.c`

The link module refuses some SENDs at once. Examples are an unauthorized
destination, the engine's own node, a closing engine, and a full node queue
whose messages are all on the wire. The engine completes such a SEND RETRY
only `retry_ns` later, through the replica's deferred ring (`complete_now`,
`vsr_io_engine_complete_later`; decisions/step-loop). A SEND evicted from a
full node queue takes the same path (decisions/send-queue-rules).

The delay is there because the core sends again as soon as a SEND fails
(`VSR_TAG_SEND` in `src/protocol.c` marks the peer for a heartbeat).
Feeding the RETRY in the same poll made a hot loop. The cost is `retry_ns`
of latency on every refused destination.

A backoff in the core for failed SENDs would be the better pacing. With
one, the engine could complete a refused SEND at once.
