# Send size selects zero-copy; pool residency selects fixed buffers

Governs: `src/io/link.c`, `src/io/link.h`, `src/sim/net.c`, `tests/unit/link.c`, `tests/integration/executor_conformance.c`
Formerly: 38, 138

Send queues are per node, and the node's carrier link drains its queue
(decisions/carrier-link-rule). One kernel send is in flight per link, and a
link writes its frame headers into its own send slab, a pool slab
(decisions/send-build-ring).

A link chooses each send's flags by an exact rule:

- Sum the bytes in the vectors of this send, including frame headers. If
  the total is below `zero_copy_bytes`, or the link's zero-copy has been
  refused, send plain `VECTORED`: the kernel copies the bytes.
- Otherwise use `SEND_ZERO_COPY | VECTORED`. Add `FIXED_BUFFER` on the
  pool's single registered region only if every vector lies inside it.
  With any vector outside the pool, the kernel pins pages per send.

The kernel refuses a zero-copy send with `-EOPNOTSUPP` on a socket that has
none (Linux has no zero-copy send on `AF_UNIX`): the result carries `MORE`
and a NOTIF follows. The link takes that result as a short send of nothing,
sends the same bytes again, and sends them and every later send of the link
as plain `VECTORED` sends (`vsr_io_link.plain_sends`). The simulation
refuses a zero-copy send on `AF_UNIX` the same way, and
`tests/integration/executor_conformance` checks the refusal on both
executors.

Why: the core keeps one SEND outstanding per peer and cannot reuse its
buffers until the kernel stops reading them. A small TCP zero-copy send
can therefore hold up the next request until the peer ACKs: even if its
bytes arrived at once, the NOTIF may wait for the delayed-ACK timer. A
small copy completes at its result instead. For large sends the pool's
one registered region makes the fixed-buffer check a range test.

vsr-io.h promises `AF_UNIX` addresses (decisions/raw-socket-addresses).
Refusal tells the link what its socket supports at the cost of one resent
send, without failing the link or changing the executor's CQE contract.

Rejected:

- Per-link queues: several links to a node may exist, and the queue must
  survive a carrier change.
- Pipelined sends: two sends on one socket may complete out of order.
- Choosing by address family when the link is made: an adopted
  descriptor's family is unknown without a synchronous call, which the
  engine's primitives may not make (decisions/pure-engine-primitives).
- Waiting for `GETSOCKOPT(SO_DOMAIN)` at adoption to choose send flags:
  a round trip for what the refusal already tells. The query for the TCP
  retransmission cap does not gate sends (decisions/peer-retransmission-bound).
- An executor that silently downgrades the send: it breaks the
  two-completion contract of a zero-copy send.
