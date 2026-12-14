# Starvation outlives the ring, a caller release is immediate, and a failed provide is fatal

Governs: `src/io/pool.c`, `src/io/pool.h`, `src/io/engine.c`, `src/io/loop.c`
Formerly: io-design 61

- Losing the ring keeps the starvation flag: a receive that ended
  `-ENOBUFS` is re-armed once a new ring holds a buffer.
- `vsr_io_pool_caller_release` returns the slab's place in the caller's
  share at once (decisions/pool-shares), while other holders keep the slab
  out of the ring until they drop it.
- The engine calls `ring_lost` only after translating every reaped
  completion: at `vsr_io_deinit`, once the engine is closed with every
  slot free, after it unregisters the ring.
- Provision cannot fail for a ring sized at least `slabs`. The slabs go to
  the ring through the `PROVIDE` record that ends `vsr_io_prepare`'s batch
  (decisions/pure-engine-primitives), which completes only when it fails,
  so such a completion is fatal through `vsr_io_stats.failure`, like the
  other fatal executor failures (decisions/executor-contract-conformance).

Why: Each was a case the pool's model test needed an answer for and no
rule stated. The fatal rule avoids a rollback path that nothing would use.

Rejected:

- Clearing starvation at ring loss: a receive that ended `-ENOBUFS` before
  the loss would never be re-armed.
- Rolling back a failed provide: a rollback path with no user, for a
  failure the ring's size rules out.
