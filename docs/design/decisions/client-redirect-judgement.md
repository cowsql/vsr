# A redirect is judged against what the client already knows

Governs: `src/client/client.c`, `include/vsr-client.h`
Formerly: io-design 63

The client judges `NOT_PRIMARY` and `NEW_EPOCH` replies against its own
state before acting:

- A `NOT_PRIMARY` from an older view than the client knows does not move
  the client's primary.
- A `NOT_PRIMARY` is IGNORE when, once weighed, the client's primary is the
  attempt's own target in the attempt's routing epoch; the attempt's
  timeout covers it. Otherwise the lane retries at the primary when one is
  known, and else waits `backoff_ns`, after which it tries the next member.
- A `NEW_EPOCH` carrying the attempt's own routing epoch is a late duplicate
  and IGNORE.
- A `NEW_EPOCH` that leaves the routing epoch where the attempt had it
  comes from a lagging replica: the client stops taking that replica for
  the primary and the lane waits `backoff_ns`. When the routing epoch has
  moved past the attempt's, the lane retries with it.

Why: the core never sends `NEW_EPOCH` within the request's own epoch, so one
carrying it is a duplicate. A duplicated or stale redirect must not make the
client forget a good primary.

Rejected: treating every `NOT_PRIMARY` as a WAIT. It makes no use of what
the client already knows, so it cannot tell a stale or duplicated redirect
from a real one.
