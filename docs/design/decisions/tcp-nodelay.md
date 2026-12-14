# TCP_NODELAY is one best-effort SETSOCKOPT on the link's connect slot

Governs: `src/io/link.c`, `src/io/link.h`, `include/vsr-io.h`, `src/sim/net.c`
Formerly: io-design 85

With `options.nodelay`, every socket the engine takes over
(decisions/link-descriptor-takeover) gets one `SETSOCKOPT` record of
`TCP_NODELAY` on the link's connect slot, which is idle after the takeover.
The record is tagged `VSR_IO_STAGE_NODELAY`, and its result is ignored. A
dialed `AF_UNIX` peer skips it (decisions/raw-socket-addresses). A closing
link waits for the record, which completes at once
(decisions/closing-link-cancels).

Why: the option is an optimisation, so a failure, such as an `AF_UNIX`
acceptor's, must not close the link. The connect slot is already counted per
link, so the record needs no slot of its own.

Rejected: a dedicated slot, which adds a slot per link for one record;
`SKIP_SUCCESS` with a foreign owner tag, which hides the record's owner;
chaining it before the receive, which lets its failure cancel the receive.
