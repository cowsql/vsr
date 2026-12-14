# Caller bytes in lent pool slabs send from fixed buffers, other caller memory without registration, and pool slabs are lent to the caller

Governs: `src/io/pool.c`, `src/io/pool.h`, `src/io/link.c`, `include/vsr-io.h`
Formerly: io-design 29

The only memory the engine sends from fixed buffers is the pool, its one
registered region. A send whose vectors all lie in the pool, caller bytes
in a lent slab included, is zero-copy on fixed buffers. A send from any
other caller memory needs no registration: it is zero-copy at or above
`zero_copy_bytes` and a plain send below it. A link whose zero-copy the
socket refused sends plain (decisions/send-flag-rule).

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
