# A redirect is judged against what the client already knows

Governs: `src/client/client.c`, `include/vsr-client.h`
Formerly: io-design 63

The client judges `NOT_PRIMARY` and `NEW_EPOCH` replies against its own
state before acting:

- A `NOT_PRIMARY` from an older view than the client knows changes nothing.
- A `NOT_PRIMARY` naming no primary is IGNORE when the client's primary is
  the attempt's own target; otherwise the attempt moves to the next target.
- A `NEW_EPOCH` carrying the attempt's own routing epoch is a late duplicate
  and IGNORE.

Why: the core never sends `NEW_EPOCH` within the request's own epoch, so one
carrying it is a duplicate. A duplicated or stale redirect must not make the
client forget a good primary.

Rejected: treating every `NOT_PRIMARY` as a WAIT. It makes no use of what
the client already knows, so it cannot tell a stale or duplicated redirect
from a real one.
