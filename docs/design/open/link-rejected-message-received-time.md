# A rejected body or stream frame moves the node's last received time

Kind: bug
Affects: `src/io/link.c`, `src/io/engine.c`, `src/io/stream.c`

The public contract (`include/vsr-io.h`, the `last_received_ns` field:
"Last frame accepted from the node") and decisions/link-status-query treat
the time `vsr_io_node_status` reports as a sign of accepted frames, yet the
code moves it on a rejected MESSAGE body and on a refused stream frame.

`link_message` checks the envelope and the sender's authorization itself,
then hands the body to `vsr_io_engine_deliver`. When the replica's decoder
rejects the body, or the decoded cluster is not the replica's, the engine
counts the frame in `frames_rejected`, drops it and returns true, as it does
for a delivered one. `link_message` reads only that true and sets the
node's `last_received_ns`. A peer that sends only bodies the replica
refuses therefore looks alive to the status query.

On a stream link, `vsr_io_streams_frame` returns true for a frame it
refuses as for one it takes. It closes the link `-EPROTO` for a frame that
is no valid request or that the stream's state refuses, and `-ECANCELED`
for a request that arrives while the streams shut down. `link_close` keeps
the link's `node_index`, so `link_frame` then sets `last_received_ns`.

No test covers either path: the unit tests check `last_received_ns` only
after accepted frames.

To close it: have `vsr_io_engine_deliver` tell a delivered body from a
rejected one and `vsr_io_streams_frame` a taken frame from a refused one,
and have `link_message` and `link_frame` update `last_received_ns` only for
the former. The link's state cannot tell the frames apart, since an accepted
END closes the link too. Then test that a rejected body and a refused stream
frame leave the time where it was.
