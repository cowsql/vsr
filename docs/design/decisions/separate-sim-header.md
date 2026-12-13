# The simulation has its own header, vsr-sim.h

Governs: `include/vsr-sim.h`, `include/vsr-io.h`
Formerly: io-design 9

The deterministic simulation is declared in `include/vsr-sim.h`, apart from
the I/O contract in `include/vsr-io.h`. It provides a world (virtual clock,
network, disks, entropy and fault injection, all deterministic from one seed)
and one executor handle per node over it. It is a public library, not
test-only code, because applications build their own end-to-end tests on it;
it may allocate internally, while the application core it hosts does not.

Why: the world has its own large surface for faults, clocks and inspection,
which a production user of `vsr-io.h` never needs to read.

Rejected: everything in one header. It would mix the simulation's surface
into the production contract.
