# Sans-IO application mode is the organizing principle

Governs: `include/vsr-sim.h`, `include/vsr-io.h`, `src/sim/world.c`
Formerly: 7

The application core is a sans-IO state machine, as the VSR core is: it pulls
ops from the engine, emits its own I/O as records, receives time explicitly
and takes arenas instead of allocating. The application owns the loop. Its
outer driver handles the clock, submission, waiting, completions and wakeups.
With a driver over `vsr-sim.h` (one world, one executor handle per node),
an application written against the shared records can run end to end in the
simulation without changing its core or the engine. Operations that bypass
records need their own simulation stand-in. The shape of the boundary
follows from it (decisions/no-application-callbacks).

Why: end-to-end deterministic testing of the whole application node, as the
core already enjoys: every run replays from its seed, and crashes, faults and
recovery of the application are exercised in the virtual cluster rather than
only against real hardware.

Rejected: testing the application only over real I/O. Real I/O cannot replay
a failure from a seed, and the ownership and fault cases hardest to catch on
hardware would stay untested.
