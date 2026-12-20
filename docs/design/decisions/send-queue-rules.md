# A node's send queue waits for buffer release, and an evicted SEND retries paced

Governs: `src/io/link.c`, `src/io/engine.h`, `src/io/loop.c`, `tests/unit/link.c`
Formerly: 83, 136

- A message's `end` is assigned when its encoding starts, so the messages
  on a link's stream are a prefix of the node's queue.
- A carrier change or loss RETIRES that prefix
  (decisions/carrier-link-rule). Each retired message names the old link
  and completes RETRY once its bytes are released, or at once when that
  link has no live send, so completions may leave the queue out of order.
  A plain send releases at its result, while an accepted zero-copy send
  releases at its NOTIF. An older live send still holds back release past
  its start (decisions/send-build-ring). A demoted link that had a frame
  half sent or a build pending closes with `-ECANCELED`.
- A node with no carrier and no peer dial pending retries its waiting
  messages at once: after a failed dial, a lost carrier, or an unanswered
  `LINK_WANTED`.
- `vsr_io_node_clear` completes everything queued for the node at once with
  RETRY, and shutdown with CANCELLED.
- A full queue evicts the oldest message not on the wire in favour of the
  newcomer, or refuses the newcomer when every queued message is on the
  wire.
- An undigestible message, an unattached replica, a closing engine, and an
  unknown, unauthorized or own destination make the link module refuse the
  SEND with RETRY.
- An evicted or refused SEND completes RETRY through the owning replica's
  deferred ring, `retry_ns` later (`vsr_io_engine_complete_later`, in the
  engine kernel so that `link.c` links without the loop), not in the poll
  that decided it (decisions/step-loop).
- Peer dialing counts peer links only (`node_peer_pending`, `carrier`), so
  a stream link never blocks a peer dial.

Why:

- Bytes on a lost or demoted link are never delivered by the next one, and
  a torn stream would corrupt the peer's carving.
- A SEND completion releases the buffers (vsr.h), so nothing may complete
  while a zero-copy send still reads them; a message on the wire cannot
  yield without the same hazard.
- The core retries protocol work on any SEND failure, so RETRY says it all.
- The eviction is decided while the newer SEND is routed, inside the step
  loop. A RETRY fed in the same poll makes the core send again at once (a
  failed SEND marks the peer for a heartbeat, and the epochs extension
  restarts its START_EPOCH broadcast at any failed epoch SEND), and that
  SEND evicts the next queued one: with a node's queue full, as for a
  member added by a RECONFIGURE before its node runs, one poll would never
  end. `tests/integration/engine`'s `test_queue_full` reproduces it with a
  queue one message deep.

Rejected:

- Completing the prefix at once: a use-after-free window until the NOTIF.
- In-order completion: the new carrier's messages blocked behind a demoted
  link's NOTIF.
- FAILED for a bad message: RETRY already makes the core retry.
- Waiting out the backoff with the queue: the core retries under its own
  timer.
- Refusing the newcomer instead of evicting: the newest message, a
  heartbeat carrying the latest commit, is the one that matters.
- Pacing inside the link module: it has no replica clock.
- Relying on the step cap: the poll then reports MORE for ever.
