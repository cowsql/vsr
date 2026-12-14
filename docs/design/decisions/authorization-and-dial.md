# Authorizations name known nodes, and a node's want drives its dials

Governs: `src/io/link.c`, `src/io/engine.c`, `include/vsr-io.h`, `tests/unit/link.c`
Formerly: io-design 73

Authorization:

- `vsr_io_authorize` names a node already in the node table, and is
  `EINVAL` otherwise.
- An identical re-authorization still wants a link.
- Revoking closes the node's links only once no (cluster, replica) names
  the node any more.
- `vsr_io_node_clear` removes the node's authorizations.
- An inbound HELLO or an `EXTERNAL` completion naming a node not in the
  table is refused. One naming the engine's own node is refused the same
  way (decisions/own-identity-refused).

Dialing:

- The engine never dials, nor emits `LINK_WANTED`, for its own node id.
- A node's want is set by an authorization, or by a SEND, while the node
  has no carrier. It is cleared when a peer link to it is established, and
  when no authorization names the node any more. A carrier that is lost,
  idle-closed or not, is therefore redialed by the next SEND or
  authorization. A wanted node with an address is dialed; one without is
  announced with `LINK_WANTED` (decisions/caller-owned-listeners).
- A dialed link that fails at any step before it is established (connect,
  handshake, timeout, refusal, takeover) backs off like a refused connect.
  So does an adopted link with flags 0 or `HANDSHAKE | OUTBOUND`.
- An inbound link's failure schedules nothing. It sets the node's last
  error only once the link has identified its node.
- A stream dial ignores the backoff and backs nothing off
  (decisions/stream-links).

Why:

- An unknown node can never match a link, so authorizing it would only
  hide a configuration error.
- A node authorized for two clusters must keep its link when one of them
  is revoked.
- A handshake refused in a tight loop would otherwise redial without
  pause.

Rejected: dangling authorizations for unknown nodes; closing every link on
any revoke; backoff for connect failures only.
