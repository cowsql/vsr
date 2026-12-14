# A MESSAGE that fails its checks is dropped and counted, the link kept

Governs: `src/io/link.c`, `src/io/engine.c`
Formerly: 75

On the receive path the link module reads a MESSAGE envelope's `cluster`
and `from`, resolves the cluster's replica, and requires
`vsr_io_links_lookup(cluster, from)` to be the link's node. The engine then
checks only that the decoded cluster is the replica's
(decisions/engine-kernel-limits).

- Dropped and counted in `frames_rejected`, the link staying up: a MESSAGE
  whose body is shorter than its envelope, whose cluster has no replica on
  this engine or only one whose STOP was submitted, or whose `from` is not
  authorized for the link's node; and a body the replica's decoder rejects
  or whose decoded cluster is not the replica's.
- Closing the link with `-EPROTO`: a MESSAGE before the handshake, or on a
  stream link.
- A MESSAGE dropped by the link module leaves the node's `last_received_ns`
  alone. One the engine drops still updates it, since
  `vsr_io_engine_deliver` returns true for a rejected body as for a
  delivered one (open/link-rejected-message-received-time).

Why: after such a frame the byte stream is intact, so closing the link
would only make it flap, for a detached replica or for a peer whose
authorization is stale. A stream link never carries MESSAGEs, and nothing
but a handshake may come before one.

Rejected: closing the link on an unauthorized sender, which flaps the link
on a stale authorization; leaving the check to the engine, which does not
know the link's node.
