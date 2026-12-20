# Lent slabs qualify large sends for fixed buffers; other caller memory needs no registration

Governs: `src/io/pool.c`, `src/io/pool.h`, `src/io/link.c`, `include/vsr-io.h`
Formerly: 29

The only memory the engine sends from fixed buffers is the pool, its one
registered region. Below `zero_copy_bytes` total, even a send entirely
from lent slabs goes plain. At or above it a send is zero-copy, with fixed
buffers only if every vector lies in the pool. Other caller memory needs
no registration. A link whose zero-copy the socket refused always sends
plain (decisions/send-flag-rule).

Pool slabs are lendable to the caller: `vsr_io_slab_acquire` lends one,
whose bytes the caller may fill and send from the registered region, and
`vsr_io_slab_release` returns it. The caller holds at most
`vsr_io_limits.caller_slabs` slabs at once, and the pool keeps the part of
that share the caller does not hold out of the ring, so an acquire can
succeed under load (decisions/pool-shares). With the default of 0 the
caller has no share and every acquire returns `ELIMIT`.

Why: The primary's hottest send is its own request bodies, which live in
application memory.

Rejected:

- Leaving caller-memory sends unspecified: the hottest send would have no
  defined path.
- Deferring the slab helper: the same sends need registered memory now.
