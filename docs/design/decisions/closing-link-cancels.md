# A closing link cancels its in-flight CONNECT or preamble RECV before closing

Governs: `src/io/link.c`
Formerly: io-design 87

When a closing link has a `CONNECT` or the `EXTERNAL` preamble `RECV` in
flight on its raw descriptor, a `CANCEL` of that record precedes the raw
`CLOSE` on the link's shutdown slot, so the handshake timeout frees the
link's entry. A `SOCKET`, whose descriptor is still to come, and the
`TCP_NODELAY` record, which completes at once (decisions/tcp-nodelay), are
waited for instead.

Why: a `CONNECT` to a black hole lasts the kernel's SYN retries, and a
silent peer's preamble `RECV` never completes. Without the cancel the entry
stays CLOSING with its descriptor, so a few silent connections exhaust the
link table, and `vsr_io_close` waits on a dead dial.

Rejected: closing the descriptor without a cancel, since io_uring keeps the
request alive; a shorter socket-level timeout, which still holds the entry
for the timeout and does not cover a silent preamble.
