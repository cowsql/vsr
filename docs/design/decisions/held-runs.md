# A link holds a bounded table of received runs and reassembles only the straddling frame

Governs: `src/io/link.c`, `src/io/link.h`, `tests/integration/streams.c`
Formerly: 76, 139

The unconsumed bytes of a link are its PARTIAL run plus, in arrival order,
up to `links.held_per_link` later runs, each holding exactly one pool
reference. A peer link holds up to `VSR_IO_LINK_HELD` (8) runs. A STREAM
link holds up to the pool's slab count, `max(8, slabs)`, and the links
region sizes the table per link for it.

- A frame whose partial is followed by a held run is copied into a
  reassembly slab acquired for it (`vsr_io_pool_acquire` with internal
  priority, decisions/pool-shares), header first and up to the frame's end
  only, so the bytes after it stay in place. The slab is released once the
  frame is consumed.
- Without a free slab the runs stay held. Like a MESSAGE whose replica takes
  no more (decisions/message-and-load-leases), they are retried at every
  `vsr_io_links_poll` (`retry`, `retries_due`).
- A link that would need a further held run closes with `-ENOBUFS`.
- Closing a link releases every run it holds.

A paused stream link (decisions/paused-stream-receive) holds what the
kernel delivered before its receive's cancel took effect: a run per slab
the kernel filled, which the pool's slab count bounds.

Why:

- The kernel keeps delivering into ring slabs while the pool has no FREE
  slab, so waiting must hold what arrives, and a fixed per-link table
  bounds that memory.
- Copying only the frame keeps the reassembly to one frame per straddle.
- `-ENOBUFS` is a resource failure, one the dialer backs off from.
- A stream link's runs need the pool's bound: the whole of one reap batch
  is carved inside `vsr_io_complete`, before the caller can complete a DATA
  op, so with a window of two the third chunk blocks and every later
  delivery of the batch needs a held run. Ordinary bulk transfers exceed
  eight runs of a 16 KiB slab (about 128 KiB), which would close the link
  `-ENOBUFS` and end the transfer RETRY (`tests/integration/streams`,
  `test_burst`).

Rejected:

- An eager reassembly slab per link: `links * slab_bytes` more memory.
- Cancelling a peer link's receive while it waits: the held table bounds
  what arrives without it.
- Copying whole deliveries instead of the straddling frame.
- Pausing a stream link earlier: the batch is already reaped when it
  blocks.
- One-shot receives on stream links: an SQE per slab.
- Credit frames: a round trip per window.
- A larger fixed bound: any bound under the pool is a burst away.
