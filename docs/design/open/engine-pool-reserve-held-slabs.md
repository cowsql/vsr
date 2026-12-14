# The pool's reserve does not cover slabs held past their purpose

Kind: gap
Affects: `src/io/pool.c`, `src/io/engine.c`, `src/io/stream.c`, `src/io/snapshot.c`

The engine's reserve (`vsr_io_engine_reserve`, decisions/pool-shares) covers
each internal holder that acquires a fresh slab, once. Only a slab handed to
an engine lease stops counting against it (`vsr_io_pool_handoff`): a cold
LOAD result, a reassembled MESSAGE. Other slabs that stay with a holder past
their purpose keep counting until released:

- a reassembled stream chunk that its DATA op holds, up to the window;
- a snapshot staging slab of a stalled capture.

While they are held, the internal users take the caller's untaken share.
Past it, they wait and retry at poll. Internal work then waits on the
caller, or on a capture that does not move.

The snapshot module's unit harness runs with `caller_slabs = 0`, the
configuration where a fetch once starved its own stream link.

Two things would close it: a reserve sized for these long holds, or a
handoff that stops counting a slab once its holder only keeps it for the
caller.
