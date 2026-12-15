# The virtual cluster is single-threaded and deterministic

Governs: `src/sim/world.c`, `include/vsr-sim.h`, `src/sim/exec.c`
Formerly: 10

The simulated world runs every node in one thread. In simulation
`submit_and_wait` never blocks. The harness runs each ready node's
iteration in turn, then calls `vsr_sim_advance`. That call delivers what is
due now, or else moves the virtual clock to the earliest pending event or
node wake time, a deadline or the end of a `min_wait_ns`
(decisions/sim-errors-and-advance gives what it counts).
Network, disks, clocks, entropy and faults are all drawn from one seeded
generator, which the harness's own random choices share. So every run
replays from its seed and the harness's sequence of calls. Each node's clock
is the world clock plus a per-node offset, monotonic while the node lives;
a restart draws a new offset. Timer jitter is late-only.

Why: replay by seed, as the core's existing simulator does. A failure found
at random is reproduced exactly and can be traced step by step.

Rejected: a multi-threaded simulation. Thread scheduling would make runs
irreproducible, losing replay by seed.
