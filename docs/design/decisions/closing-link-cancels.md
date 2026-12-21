# A closing link cancels its in-flight CONNECT or preamble RECV before closing

Governs: `src/io/link.c`
Formerly: 87

When a closing link has a `CONNECT` or the `EXTERNAL` preamble `RECV` in
flight on its raw descriptor, a `CANCEL` of that record precedes the raw
`CLOSE` on the link's shutdown slot. Whatever closes the link then frees
its entry: the dial timeout, armed at the dial and so covering the
`CONNECT`, the handshake timeout, armed once the socket is connected and
so covering the preamble `RECV`, a revoke, `vsr_io_node_clear`, an address
change or shutdown. A `SOCKET` (whose descriptor is still to come), the
socket options (decisions/tcp-nodelay, decisions/peer-retransmission-bound),
and the takeover's `FILES_UPDATE` (decisions/link-descriptor-takeover) are
waited for instead. So is the caller holding an `EXTERNAL` descriptor,
until its `HANDSHAKE` completion returns it.

Why: a `CONNECT` to a black hole lasts the kernel's SYN retries, and a
silent peer's preamble `RECV` never completes. Without the cancel the entry
stays CLOSING with its descriptor, so a few silent connections exhaust the
link table, and `vsr_io_close` waits on a dead dial.

Rejected: closing the descriptor without a cancel, since io_uring keeps the
request alive; a shorter socket-level timeout, which still holds the entry
for the timeout and does not cover a silent preamble.
