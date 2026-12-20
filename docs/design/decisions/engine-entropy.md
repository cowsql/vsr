# The engine draws its entropy from a generator seeded once at init

Governs: `src/io/engine.c`, `src/io/engine.h`, `include/vsr-io.h`, `tests/unit/engine_tables.c`
Formerly: 134

The engine's entropy is a generator, xoshiro256\*\*, in `struct vsr_io`.
`vsr_io_init` copies the caller's `vsr_io_options.seed[4]` and seeds the
engine's generator once from it. An all-zero seed, a state the generator
never leaves, gets a fixed nonzero first word instead.
`vsr_io_engine_random` draws link nonces, snapshot IDs and the store's
generation from that state. The caller supplies a fresh seed at each init
where repeated values matter. A fixed seed replays the same sequence.

The values are unique, not secret. A keyed handshake that needs secret
nonces must draw them from an entropy pool the loop refills, not from the
executor mid-step.

Why: Uniqueness is all the current users need: nonces tell HELLOs apart,
and ids and generations must not repeat. One seed per engine keeps the
draw out of the primitives.

Rejected:

- Fetching entropy from the record executor: the engine takes a seed as
  data and knows no executor (decisions/pure-engine-primitives).
- Reseeding per replica: no user needs it.
