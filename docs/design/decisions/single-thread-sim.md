# The virtual cluster is single-threaded and deterministic

Governs: `src/sim/world.c`, `include/vsr-sim.h`, `src/sim/exec.c`
Formerly: io-design 10

The simulated world runs every node in one thread. In simulation
`submit_and_wait` never blocks: the harness runs each node's iteration in
turn and advances the virtual clock to the earliest deadline when every node
is idle (decisions/sim-errors-and-advance gives what `vsr_sim_advance`
counts). Network, disks, clocks, entropy and faults are all drawn from one
seed, so every run replays from its seed. Each node's clock is monotonic,
with a per-node offset and late-only timer jitter.

Why: replay by seed, as the core's existing simulator does. A failure found
at random is reproduced exactly and can be traced step by step.

Rejected: a multi-threaded simulation. Thread scheduling would make runs
irreproducible, losing replay by seed.
