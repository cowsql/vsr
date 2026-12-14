# Clients are topology-aware, and nodes never forward requests

Governs: `include/vsr-client.h`, `src/client/client.c`
Formerly: io-design 22

The application's remote client speaks the application's protocol to an
application node and knows the topology: it sends writes and linearizable
reads to the primary and causal reads to any full replica, carrying the
applied position from earlier operations into causal reads. A write arriving
at a backup gets an error naming the primary; on a stale topology the client
rediscovers. No node forwards a request to the primary.

- A linearizable read is served by the primary only, with a fresh quorum
  round per admission and no leases or clock assumptions; reads admitted
  before a probe starts share one round.
- A causal read is served by any NORMAL full replica once its applied
  position covers the client's min_op: read-your-writes and monotonic reads
  for one client, a consistent snapshot of a committed prefix that may be
  stale.

Why: steady state has no extra hop. Rediscovery costs one extra round trip
per topology change, which is rare, so it is negligible on average.

Rejected: forwarding requests from backups to the primary, by the node
embedding the client bookkeeping and relaying. Every request reaching a
backup would pay an extra hop in steady state.
