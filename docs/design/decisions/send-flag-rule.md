# Sends are zero-copy by a vector range rule, plain once a link's zero-copy is refused

Governs: `src/io/link.c`, `src/io/link.h`, `src/sim/net.c`, `tests/unit/link.c`, `tests/integration/executor_conformance.c`
Formerly: 38, 138

Send queues are per node, and the node's carrier link drains its queue
(decisions/carrier-link-rule). One kernel send is in flight per link, and a
link writes its frame headers into its own send slab, a pool slab
(decisions/send-build-ring).

A link chooses each send's flags by an exact rule:

- Every vector inside the pool region (frame headers, received bytes,
  caller bytes in taken slabs): `SEND_ZERO_COPY | VECTORED | FIXED_BUFFER`
  on the pool's single registered region.
- Any vector outside the pool (the tail ring, the core's arena, caller
  memory): zero-copy without `FIXED_BUFFER`, which pins the pages per send,
  when the send's total bytes, all its vectors summed, are at or above
  `zero_copy_bytes`; a plain send, a kernel copy, below it.
- Once the link's zero-copy has been refused: plain `VECTORED`.

The kernel refuses a zero-copy send with `-EOPNOTSUPP` on a socket that has
none (Linux has no zero-copy send on `AF_UNIX`): the result carries `MORE`
and a NOTIF follows. The link takes that result as a short send of nothing,
sends the same bytes again, and sends them and every later send of the link
as plain `VECTORED` sends (`vsr_io_link.plain_sends`). The simulation
refuses a zero-copy send on `AF_UNIX` the same way, and
`tests/integration/executor_conformance` checks the refusal on both
executors.

Why: the pool is one registered region, so the check is a range test. The
NOTIF of a zero-copy send is exactly when the core's SEND completion rule
is met: the buffers are no longer read. Two sends on one socket may complete
out of order, so a link has one in flight. vsr-io.h promises `AF_UNIX`
addresses, pathname or abstract (decisions/raw-socket-addresses), and the
range rule makes every send from the pool zero-copy, frame headers always:
without the fall-back, every `AF_UNIX` link over a real ring dies in its
handshake with `-EOPNOTSUPP` and redials forever, while a simulation that
accepted the sends would hide it. The refusal itself tells the link what
its socket supports, at the cost of one resent send per link.

Rejected:

- Per-link queues: several links to a node may exist, and the queue must
  survive a carrier change.
- Pipelined sends: two sends on one socket may complete out of order.
- Choosing by address family when the link is made: an adopted
  descriptor's family is unknown without a synchronous call, which the
  engine's primitives may not make (decisions/pure-engine-primitives).
- A `GETSOCKOPT` of `SO_DOMAIN` at adoption: a round trip per link for what
  the refusal already tells.
- An executor that silently downgrades the send: it breaks the
  two-completion contract of a zero-copy send.
