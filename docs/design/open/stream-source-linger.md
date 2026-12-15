# A source's linger can end before a slow requester reads the END

Kind: gap
Affects: `src/io/stream.c`, `src/io/link.c`

After its END op, a source lingers on its link until the requester closes it
(decisions/stream-close-order). Its inactivity timer bounds the linger, and
nothing re-arms the timer while the requester reads, because the source
cannot see those reads. If a requester takes longer than
`handshake_timeout_ns` to drain what the socket buffer held when the source
ended, the source closes first.

The requester then reads the rest and the EOF when it next receives. A
multishot receive can post data and the EOF in one completion batch while
a frame waits for a window unit. The requester's link then closes `-EPIPE`
with the END frame still held, so the transfer ends RETRY at the requester
while the source reported OK. A transfer that fits the socket buffer ends
the source at once. `tests/integration/streams.c` raises the timeout for
its slow drip.

To close it: add a progress frame from the requester that re-arms the
source's linger. That is a wire change.
