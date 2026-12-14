# A stream link whose frame cannot be taken pauses its receive

Governs: `src/io/link.c`, `src/io/stream.h`, `tests/integration/streams.c`, `tests/unit/stream.c`
Formerly: io-design 99

A STREAM link whose frame the stream module cannot take
(`vsr_io_streams_frame` returns false: the requester's window, or the
forwarded ring, is full) PAUSES its receive.

- The next prepare cancels its multishot `RECV`: a `CANCEL` on the link's
  shutdown slot, one completion whose result is ignored. The receive's
  `-ECANCELED` termination is not a loss.
- No receive is re-armed while the link is paused or that `CANCEL` is out.
- The pause lifts when a poll's retry carves every byte the link holds:
  the stream freed a window unit, or the ring drained.
- While paused, the socket buffer fills and the TCP window throttles the
  source.
- A paused link reads a reset or EOF only when it receives again.
- What the link receives before the cancel takes effect, a run per slab
  the kernel filled, is held up to the pool's slab count
  (decisions/held-runs).

Peer links never pause: a blocked MESSAGE holds up to `VSR_IO_LINK_HELD`
runs, then the link closes with `-ENOBUFS` (decisions/held-runs).

Why: the stream contract says receiving pauses when the caller is behind,
and TCP does the rest. Without the pause a requester whose caller fell
behind would have its link closed `-ENOBUFS` after eight held runs (about
32 KiB with page slabs), well before the pool starved, and the transfer
would end RETRY while the source may have reported OK. The held runs only
absorb what the kernel delivered before the cancel took effect.

Rejected:

- A larger held bound as the throttle instead of the pause: memory per
  link, and a burst is not bounded by it either; the held runs bound only
  what arrives before the cancel.
- One-shot receives on stream links: an SQE per slab of a bulk transfer.
- Credit frames in the stream protocol: a round trip per window.
