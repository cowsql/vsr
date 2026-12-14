# The step loop bounds each step by the forwarded ring's room and feeds at-once completions `retry_ns` later

Governs: `src/io/loop.c`, `src/io/engine.c`, `src/io/engine.h`, `tests/unit/engine.c`, `tests/integration/engine.c`, `tests/regression/dead_backup_apply.c`
Formerly: io-design 129

- Each `vsr_step_many` update's capacity is at most the room left in the
  forwarded ring (and at most the core's `operations`), so every op a step
  emits is routed at once.
- The events are offered in this order: the internal completions, the
  priority ring, the MESSAGEs, the other caller events and TIME, TIME
  until it was consumed once per poll.
- When the core reports `INPUT_BLOCKED` at a MESSAGE or at another caller
  event, that queue sits out the rest of the poll. Blocked at an internal
  completion or a priority event, the replica's steps end for the poll.
- An event the core refuses (a negative status at that event) is dropped
  and counted: a caller lease is returned by RELEASE, an engine lease
  freed, a MESSAGE also counted in `frames_rejected`. A refused TIME ends
  TIME for the poll.
- The poll's time never goes back: `now` is clamped to the last.
- A replica takes at most 256 steps per poll; past them the poll reports
  MORE.
- A completion the routing decides at once is not fed in the same poll:
  a SEND the link module refuses, a SEND it evicts from a full node queue
  (decisions/send-queue-rules), a snapshot op's status, a malformed op's
  FAILED (decisions/routing-details). It waits `retry_ns` in a
  per-replica deferred ring, and prepare's deadline covers the earliest.
  `vsr_io_engine_complete_later` queues it; it is in the engine kernel,
  so `link.c` links without the loop.

Why: The core re-sends a failed SEND on its next step (a failed SEND
marks the peer for a heartbeat), so a RETRY fed in the same poll makes it
send again at once: to a node without an authorization the poll spun for
ever, and with a node's queue full each new SEND evicted the next queued
one. `retry_ns` is the core's own pacing for retried work. Bounding each
update by the ring's room keeps every emitted op routable without a spill
buffer. Blocked queues stop being offered, so a blocked input costs one
step per poll, not one per loop turn.

Rejected:

- Routing at-once completions in the same poll: the hot loop.
- A spill queue for ops beyond the ring: unbounded.
- A fixed step budget without the room bound: ops dropped on a full
  ring.
