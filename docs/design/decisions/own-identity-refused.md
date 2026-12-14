# A link naming the engine's own node is refused

Governs: `src/io/link.c`, `src/io/engine.c`
Formerly: io-design 86

An inbound HELLO in `TRUSTED` mode, an `EXTERNAL` handshake completion, or
a `vsr_io_adopt` that names the engine's own node id is refused like one
naming an unknown node: `-EPROTO`, `-EACCES` and `EINVAL` respectively. A
link to the own node is never legitimate, since the engine never dials
itself (decisions/authorization-and-dial).

Why: a node may list itself in its node table, and its own replicas'
authorizations name it, so the own id passes the node-table check. Without
the refusal such a link would establish, be elected the own node's carrier,
and its MESSAGEs would pass the authorization check of
decisions/engine-kernel-limits for this engine's replicas: a reflected
handshake could inject frames as the engine itself.

Rejected: leaving the check to the `EXTERNAL` caller, which leaves
`TRUSTED` mode and adopt open; dropping only such a link's MESSAGEs, which
still lets it establish and become the own node's carrier.
