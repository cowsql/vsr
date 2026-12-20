# Starvation outlives the ring, a caller release is immediate, and a failed provide is fatal

Governs: `src/io/pool.c`, `src/io/pool.h`, `src/io/engine.c`, `src/io/loop.c`
Formerly: 61

- Losing the ring keeps the starvation flag: a receive that ended
  `-ENOBUFS` is re-armed once a new ring holds a buffer.
- `vsr_io_pool_caller_release` returns the slab's place in the caller's
  share at once (decisions/pool-shares), while other holders keep the slab
  out of the ring until they drop it.
- The engine calls `ring_lost` only after translating every reaped
  completion: at `vsr_io_deinit`, once the engine is closed with every
  slot free, after it asks the registrar to unregister the ring. This
  updates engine bookkeeping, not the result of kernel unregistration.
- A ring sized for `slabs` has room for every slab the engine can provide.
  The `PROVIDE` record that ends `vsr_io_prepare`'s batch completes only
  on failure. That includes a failed head query in the Linux kit even if
  there is room in the ring (decisions/provided-ring-head). The engine
  reports any such completion as fatal in `vsr_io_stats.failure`
  (decisions/errno-classes).

Why: Each was a case the pool's model test needed an answer for and no
rule stated. The fatal rule avoids a rollback path that nothing would use.

Rejected:

- Clearing starvation at ring loss: a receive that ended `-ENOBUFS` before
  the loss would never be re-armed.
- Rolling back a failed provide: the completion does not identify which
  slabs the batch handed over once the next prepare reuses the list.
