# A paused stream link can still overflow its runs and hold slabs

Kind: gap
Affects: `src/io/link.c`, `src/io/link.h`, `src/io/stream.c`

A stream link pauses when the stream module cannot take its frame because
the requester's window is full (decisions/paused-stream-receive). The link
cancels its multishot RECV, so the TCP window, not the held-run bound,
throttles the source. Until the cancel takes effect, the link keeps what the
kernel delivered, one run per slab it filled. `held_per_link` allows up to
the pool's slab count of runs per stream link (decisions/held-runs).

Two problems are left:

- Deliveries to several links can interleave inside one incremental slab.
  They can then split a slab into more runs than that, and `link_received`
  closes the link `-ENOBUFS`. The stream then ends RETRY at the requester,
  while the source may report OK.
- While paused, a link keeps the slabs it holds. The provided ring lacks
  them for other links' receives until the caller completes its DATA ops.

To close it: either bound a stream link's runs independently of how slabs
are shared, or give the held bytes back. A further question is whether a
paused link should keep its slabs at all.
