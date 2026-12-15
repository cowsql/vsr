# The engine draws its entropy from a generator seeded once at init

Governs: `src/io/engine.c`, `src/io/engine.h`, `tests/unit/engine_tables.c`
Formerly: 134

The engine's entropy is a generator, xoshiro256\*\*, in `struct vsr_io`.
`vsr_io_init` seeds it once with 32 bytes from the executor's `random`.
An all-zero seed, a state the generator never leaves, gets a fixed
nonzero first word instead. `vsr_io_engine_random` draws from it, so
link nonces, snapshot ids and the store's generation stay unique per
engine, and a simulation replays by seed.

The values are unique, not secret. A keyed handshake that needs secret
nonces must draw them from an entropy pool the loop refills, not from the
executor mid-step.

Why: Uniqueness is all the current users need: nonces tell HELLOs apart,
and ids and generations must not repeat. One seed per engine keeps the
draw out of the primitives.

Rejected:

- Calling the executor per draw: the primitives make no executor call
  (decisions/pure-engine-primitives).
- Reseeding per replica: no user needs it.
