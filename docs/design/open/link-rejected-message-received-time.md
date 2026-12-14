# A MESSAGE whose body the decoder rejects moves the node's last received time

Kind: bug
Affects: `src/io/link.c`, `src/io/engine.c`

The public contract (`include/vsr-io.h`, the `last_received_ns` field:
"Last frame accepted from the node") and decisions/link-status-query treat
the time `vsr_io_node_status` reports as a sign of accepted frames, yet the
code moves it on a rejected body.

`link_message` checks the envelope and the sender's authorization itself,
then hands the body to `vsr_io_engine_deliver`. When the replica's decoder
rejects the body, or the decoded cluster is not the replica's, the engine
counts the frame in `frames_rejected`, drops it and returns true, as it does
for a delivered one. `link_message` reads only that true and sets the
node's `last_received_ns`. A peer that sends only bodies the replica
refuses therefore looks alive to the status query.

No test covers it: the unit tests check `last_received_ns` only after
accepted frames.

To close it: have `vsr_io_engine_deliver` tell a delivered body from a
rejected one, and have `link_message` update `last_received_ns` only for
the former. Then test that a rejected body leaves the time where it was.
