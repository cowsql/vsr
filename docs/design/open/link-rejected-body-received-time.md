# A MESSAGE body the decoder rejects still updates the node's receive time

Kind: bug
Affects: `src/io/link.c`

`link_message` checks a MESSAGE's envelope and its sender's authorization,
then calls `vsr_io_engine_deliver`. When the replica's decoder rejects the
body, or the decoded cluster is not the replica's, `vsr_io_engine_deliver`
drops the frame, counts it in `frames_rejected` and returns true, as it
does for a delivered one. `link_message` takes true as delivered and sets
the node's `last_received_ns`.

decisions/message-refusals says that only an accepted frame updates
`last_received_ns`, and a body the decoder rejects is one of the refusals
it lists. So `vsr_io_node_status` can show a recent receive time for a
node whose every MESSAGE is refused.

To close it: have `vsr_io_engine_deliver` tell a refused body from a
delivered one, and update `last_received_ns` only for the delivered one.
Then test that a MESSAGE whose body fails decoding leaves the node's
`last_received_ns` as it was.
