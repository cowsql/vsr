# Cap TCP retransmission backoff after takeover

Governs: `src/io/link.c`, `src/io/link.h`, `src/io/tcp.h`, `src/sim/net.c`

The library attempts one `IPPROTO_TCP` / `TCP_RTO_MAX_MS` with the native
`int` value 1000 on each Internet socket. Like `decisions/tcp-nodelay`, it
issues a best-effort fixed-file ring record on the connect slot after
takeover. Data transfer does not wait for the option's completion or stop
on refusal. The option value stays live until completion, and closing waits
for the slot. There is no engine timer, new slot, application setting or
change on the wire.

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

Linux `v6.18:include/uapi/linux/tcp.h` defines selector 44.
`v6.18:net/ipv4/tcp.c` (`do_tcp_setsockopt`) accepts 1000–120000 ms and
updates the per-socket ceiling without rearming an already pending timer.
For an established socket with outstanding data and no `TCP_USER_TIMEOUT`
override, `v6.18:net/ipv4/tcp_timer.c` (`tcp_write_timeout`,
`retransmits_timed_out`, `tcp_model_timeout`) models the expiry threshold
as the sum of `min(200 ms × 2^i, cap)` for `i = 0…tcp_retries2`. The defaults
are 15 and a ceiling of 120 s (`v6.18:include/net/tcp.h` and
`v6.18:net/ipv4/tcp_ipv4.c`). The 1 s cap gives `0.2 + 0.4 + 0.8 + 13 × 1`
= 14.4 s, versus `0.2 × (2^10 − 1) + 6 × 120` = 924.6 s without the cap.
These are modeled elapsed thresholds checked at retransmission timer
firings, not measured disconnect times or a guarantee that a socket can
survive a particular cut.

Rejected: `TCP_USER_TIMEOUT` abandons the connection and pays for a new
dial and handshake. A send timeout in the engine cannot observe TCP
acknowledgements: a completed send is not proof of receipt. Shortening
`idle_timeout_ns` closes otherwise healthy quiet links and does not change
the retransmission clock. A namespace-wide sysctl would change sockets the
engine does not own.
