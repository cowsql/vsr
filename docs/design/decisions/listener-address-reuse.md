# Internet listeners set SO_REUSEADDR before binding

Governs: `src/io/link.c`, `tests/unit/link.c`, `tests/integration/uring_faults.c`

An IPv4 or IPv6 listener links `SETSOCKOPT(SOL_SOCKET, SO_REUSEADDR, 1)`
between `SOCKET` and `BIND` on its fixed file. Like `BIND`, the setter
skips its success completion. Unix listeners omit it: they have no TCP
`TIME_WAIT`. On Linux two live listeners still cannot own the same address:
the second engine reports `EADDRINUSE` in `vsr_io_stats.waiting`.

Why: when the listening side closes a TCP connection first, its local
port can remain in `TIME_WAIT` after the engine closes. Setting the option
on every incarnation lets its successor bind without waiting for those
connections to expire. It needs no caller-owned listener or adopt path.

Rejected: treating a refused option as a best-effort hint like the peer
retransmission ceiling. Binding without reuse would forfeit the restart
guarantee. The chain's single result also cannot identify the failed
record: decisions/one-accept-at-a-time retries the whole setup on a
shortage or environment error, and stops on a programming error.
