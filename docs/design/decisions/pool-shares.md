# The pool has four shares: the engine's reserve, the caller's, the leases' and the ring's

Governs: `src/io/pool.c`, `src/io/pool.h`, `src/io/engine.c`, `src/io/engine.h`, `include/vsr-io.h`, `tests/unit/pool.c`, `tests/unit/engine_tables.c`, `tests/unit/snapshot.c`
Formerly: 54, 127

The pool's slabs fall into four shares:

- The engine's reserve: `links + streams * stream_window + 4 * replicas + 1`
  slabs. That is a send slab per link, the chunk reads of every stream
  window, per replica a cold-load or recovery read slab and the snapshot
  module's writer, writer-cold and reader slabs, and one reassembly slab.
- The caller's share: `vsr_io_limits.caller_slabs`, the slabs
  `vsr_io_slab_acquire` may lend (decisions/send-memory-and-lent-slabs).
  The default 0 means no caller share.
- The leases' share: a slab per lease region of every attached replica
  (decisions/lease-slabs).
- The ring's share: the rest, at least `links + streams + 4`, a slab per
  link receiving.

The pool counts the slabs its internal users acquired and still hold, the
slabs the caller holds through `vsr_io_slab_acquire`, and the slabs out of
the ring that a lease holds.

- Provision keeps FREE the unheld part of the reserve, of the caller's
  share and of the leases' share; only the FREE slabs above that go to the
  ring.
- A caller acquire succeeds while the caller holds fewer than
  `caller_slabs` slabs and the FREE count exceeds the unheld part of the
  reserve; otherwise it returns `ELIMIT`.
- An internal acquire takes any FREE slab.
- A slab handed to an engine lease (a LOAD result, a reassembled MESSAGE)
  stops counting as held by an internal user and counts as held by a lease
  (decisions/message-and-load-leases).
- A caller's release returns its place in the caller's share at once,
  while other holders may still keep the slab out of the ring
  (decisions/pool-review-rules).

Minimum slabs at init: `2 * links + streams * (stream_window + 1) +
4 * replicas + 5 + caller_slabs`, the reserve, the ring's least share and
the caller's share together. Each attach adds its replica's leases' share.

Why: The kernel returns a provided slab only once it has filled it, so a
slab given to the ring is out of reach until data arrives. Provision must
therefore keep back every slab an internal user, the caller or a lease may
need: handing every FREE slab above a small reserve to the ring left a
caller unable to obtain a slab under load, and on an idle engine let a
snapshot fetch's reader slab take the last free slab before its stream
link's send slab, so the handshake stalled until the inactivity timer,
again at every retry. Comparing a caller acquire with the unheld part of
the reserve, not the whole of it, keeps the send slabs of established
links, which they take from the FREE slabs and hold for the link's life,
from using up the caller's share. A slab a lease holds counts in a share of
its own: counted against the reserve, a few LOAD results would starve the
send slabs. The ring keeps a slab per link because every link may hold one
partially carved slab while more of its frame arrives. An independent
review of the snapshot module reached the same reserve, caller's share and
ring's share, with the send slab held for a link's life as the main cause.

Rejected:

- Taking slabs back from the ring: there is no such operation short of
  unregistering the ring.
- A second registered region for callers: it breaks the single-region
  fixed-buffer rule.
- A reserve of `replicas + 1`: it counts neither the snapshot module's
  staging slabs nor a new link's send slab.
- Counting only the snapshot module's staging slabs: the send slab, the
  stream reads and the cold loads still starve.
- Releasing a link's send slab when it idles: it must be available again
  when the link wakes, so the reserve holds it either way.
- A reserve per purpose: one pool counter per module.
- Keeping the old caller rule, where provision kept `reserve +
  caller_slabs - taken` slabs FREE and an acquire failed once the FREE
  count was at the whole reserve: every established link cost the caller
  a slab.
