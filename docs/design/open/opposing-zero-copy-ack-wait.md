# Opposing zero-copy sends can each wait for the delayed ACK

Kind: gap
Affects: `src/io/link.c`, `src/sim/net.c`, `tests/unit/sim_world.c`

In `test_loopback_ack`, both directions of one TCP connection submit a
large zero-copy send before either send's data arrives. Both results and
both deliveries occur at the same virtual clock, but both NOTIFs wait the
full configured 7 ms. The segments already in flight cannot carry ACKs
for bytes that hadn't arrived when they were sent.

If the engine has a next send queued behind each of these sends, its
one-in-flight-per-peer rule can hold both next sends for the full ACK
interval even though both peers have the bytes. This is a bounded delay,
not a deadlock; choosing plain sends below a size threshold does not
remove it when both sends qualify for zero-copy. Closing this gap would
require a send or release policy that makes progress in this case
without waiting for a delayed ACK, and an engine-level test of it.
