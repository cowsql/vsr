# A lease is a decode region with a slab reference or none, and every holder counts on the slab

Governs: `src/io/replica.c`, `src/io/engine.c`, `src/io/engine.h`, `src/io/pool.c`
Formerly: 42

- A MESSAGE lease is one slab reference plus one decode region. The
  regions come from a per-replica pool of `input_leases + events` regions,
  sized from the core limits. The payload pool has a slab for each region
  (decisions/lease-slabs).
- At most `events` MESSAGEs wait for the core; the link keeps the bytes of
  the next one, as it does when no region is free, and the poll that makes
  room reports MORE, so that the next one delivers it. The other
  `input_leases` regions are what the core holds or has reserved for a
  completion (a LOAD, a CAPTURE, a FETCH), so a completion always finds
  one.
- A LOAD lease is a load region plus a slab reference, or no slab for an
  empty result and the RECOVERY one. The slab holds a cold read, or the
  records copied from the tail ring (decisions/hot-load-copies). Every OK
  LOAD completion, an empty one included, carries an engine lease holding
  the `vsr_loaded` graph. The slab reference belongs to the lease: the
  engine drops it at RELEASE, and the store has no part in it. A load waits
  in a FIFO queue while no lease is free
  (decisions/one-client-record-version gives the load rules).
- The lease regions also hold the deep copies a recovered row and a
  snapshot result need (decisions/recovered-row-deep-copy,
  decisions/snapshot-op-leases).
- A slab is refcounted. Leases on it, in-flight send vectors, stream DATA
  ops, cold reads and caller holds each hold a reference.
- A slab held by an engine lease counts against the leases' share of the
  pool, not against the engine's reserve as an internal user's slab does
  (decisions/pool-shares).

Why: Regions bound decoding memory without allocation, and one count per
slab covers every holder. One shape of LOAD completion, always leased, is
the one shape the engine turns into COMPLETE. The core admits no MESSAGE
while outstanding LOADs reserve the bytes it needs, so MESSAGEs that held
every region would wait for LOADs that wait for a region, for good. Once a
queued MESSAGE is consumed nothing else need wake the engine, so without MORE
the bytes at the link could wait for a timer. Counting a lease-held slab
against the reserve would let a few LOAD results starve the send slabs.

Rejected:

- Decoding into caller-visible slabs: decoding memory would be the
  caller's to bound, not the regions'.
- Per-message allocation: the regions bound the same memory without it.
- A LOAD lease that pins a range of the tail ring in place of a slab: the
  core may keep it for as long as it likes, and it would hold STOREs.
