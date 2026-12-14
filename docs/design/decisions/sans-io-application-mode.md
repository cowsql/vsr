# Sans-IO application mode is the organizing principle

Governs: `include/vsr-sim.h`, `include/vsr-io.h`, `src/sim/world.c`
Formerly: io-design 7

The application core is a sans-IO state machine, as the VSR core is: it pulls
ops from the engine, emits its own I/O as executor records, receives time as
events and takes arenas instead of allocating. Production and tests run the
library and the application byte-identical over `vsr_io_executor_ops`, so
under the simulation of `vsr-sim.h` (one world, one executor handle per node)
an entire application node, its own files included, is tested end to end
with no I/O, no time and no allocation inside its core. The shape of the
boundary follows from it (decisions/no-application-callbacks).

Why: end-to-end deterministic testing of the whole application node, as the
core already enjoys: every run replays from its seed, and crashes, faults and
recovery of the application are exercised in the virtual cluster rather than
only against real hardware.

Rejected: testing the application only over real I/O. Real I/O cannot replay
a failure from a seed, and the ownership and fault cases hardest to catch on
hardware would stay untested.
