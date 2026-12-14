# A MESSAGE lease is a slab reference and a decode region, a LOAD lease a load region with a slab reference, a ring pin or neither, and every holder counts on the slab

Governs: `src/io/replica.c`, `src/io/engine.c`, `src/io/engine.h`, `src/io/pool.c`
Formerly: 42

- A MESSAGE lease is one slab reference plus one decode region. The
  regions come from a per-replica pool of `input_leases + events` regions,
  sized from the core limits.
- A LOAD lease is a slab reference (a cold load), a ring pin (a hot one)
  or neither (an empty result, and the RECOVERY one), plus a load region.
  Every OK LOAD completion, an empty one included, carries an engine lease
  holding the `vsr_loaded` graph. A cold load's slab reference belongs to
  the lease: the engine drops it at RELEASE, and the store only unpins. A
  load waits in a FIFO queue while no lease is free
  (decisions/one-client-record-version gives the load rules).
- The lease regions also hold the deep copies a recovered row and a
  snapshot result need (decisions/recovered-row-deep-copy,
  decisions/snapshot-op-leases).
- A slab is refcounted. Leases on it, in-flight send vectors, stream DATA
  ops, cold reads and caller holds each hold a reference.
- A slab held by an engine lease (a cold LOAD result, a reassembled
  MESSAGE) is received data: it does not count against the engine's
  reserve as an internal user's slab does (decisions/pool-shares).

Why: Regions bound decoding memory without allocation, and one count per
slab covers every holder. One shape of LOAD completion, always leased, is
the one shape the engine turns into COMPLETE. Counting a lease-held slab
against the reserve would let a few cold LOAD results starve the send
slabs.

Rejected:

- Decoding into caller-visible slabs: decoding memory would be the
  caller's to bound, not the regions'.
- Per-message allocation: the regions bound the same memory without it.
