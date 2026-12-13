# The simulation splits segments across receive completions

Governs: `src/sim/net.c`, `include/vsr-sim.h`
Formerly: io-design 31

The simulated network delivers a stream's bytes in pieces split at random
boundaries across receive completions, so frame reassembly across
completions and slabs is exercised. Its other network faults are
partitions, delay, silent drops that stall a connection until it resets,
explicit resets and byte corruption. Duplication and reordering within a
connection are not modelled, since sockets are ordered byte streams;
reordering between connections falls out of their independent delays.

Why: real stacks split segments, and reassembly across completions and slabs
is the path most likely to hide bugs.

Rejected: whole-segment delivery only. It would never exercise reassembly.
