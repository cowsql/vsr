# A simulated corruption can leave the bytes unchanged

Kind: bug
Affects: `src/sim/net.c`, `include/vsr-sim.h`

`include/vsr-sim.h` says that `corrupt_ppm` flips bytes in flight, which
the engine's CRCs must catch. `transmit` in `src/sim/net.c` draws one to
three flips and, for each, a byte and a bit position independently. Two
flips that draw the same byte and bit cancel, so the segment arrives
intact. The segment is still marked corrupted, and its first piece is
traced as `VSR_SIM_TRACE_CORRUPT` at arrival.

The chance is about 1 in `8 * length` for two flips, so it is small for
frames but 1 in 8 for a one-byte segment. Nothing breaks today: the only
reader of the trace kind, `tests/unit/sim_world.c`, counts it for replay.
A harness that matched each corruption trace to a CRC failure would see
a corruption with no failure.

It closes when the flips draw distinct positions, or when a corruption
whose flips cancel is neither marked nor traced.
