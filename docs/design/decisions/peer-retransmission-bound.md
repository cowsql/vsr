# Cap TCP retransmission backoff after takeover

Governs: `src/io/link.c`, `src/io/link.h`, `src/sim/net.c`

The library sets `TCP_RTO_MAX_MS` to 1000 by default. Like
`decisions/tcp-nodelay`, it issues a best-effort fixed-file ring record on
the connect slot after takeover. Neither refusal nor the time the option
takes to complete prevents data transfer. The option value stays live until
completion, and closing waits for the slot. There is no engine timer, new
slot, application setting or change on the wire.

The cap is for TCP, not just for dials or HELLOs of one purpose. A stream
has the same backoff as a peer, and an inbound link need not know its
purpose yet. An adopted socket has the same policy: a fixed-file
`GETSOCKOPT(SOL_SOCKET, SO_DOMAIN)` supplies the missing family, without
inferring it from a node address. On an unknown domain or a failed query,
skip the cap. A Unix socket gets no TCP retransmission option.

Why: after a packet cut TCP may wait almost another cut's length before
trying an outstanding segment again. Limiting the interval, not the age of
the data, lets a surviving connection use a healed route promptly. More
frequent retries during the cut cost packets. On Linux the maximum RTO
also enters the elapsed-time budget for `tcp_retries2`: a socket with
unacknowledged data can expire sooner. An engine-dialed peer then relies on
demand and paced reconnection, as in the link design.

Rejected: `TCP_USER_TIMEOUT` abandons the connection and pays for a new
dial and handshake. A send timeout in the engine cannot observe TCP
acknowledgements: a completed send is not proof of receipt. Shortening
`idle_timeout_ns` closes otherwise healthy quiet links and does not change
the retransmission clock. A namespace-wide sysctl would change sockets the
engine does not own.
