# vsr-client.h is sans-IO bookkeeping, not a network client

Governs: `include/vsr-client.h`, `src/client/client.c`
Formerly: io-design 21

`vsr-client.h` has no sockets, framing, clock or allocation. It keeps:

- lanes with their incarnations and counters (decisions/client-lanes);
- the pending request, retained for retry;
- reply interpretation into a next action: retry here, go to the advertised
  primary, adopt this membership and retry, back off, fail, or done
  (decisions/client-redirect-judgement, decisions/stale-request-closes-lane);
- time-driven timeouts, from times the caller passes in;
- a topology cache, and min_op tracking for causal reads;
- export and import of its state, so the application can persist it.

The application embeds it in its own client and carries the fields in its
own protocol; submission is always local to a node. In the virtual cluster
it is one more node type, so histories are checked as clients observed them
and clients are crashed with and without durable state to verify the
exactly-once contract end to end.

Why: the application's protocol carries the fields, and submission is
always local to a node, so the library has no network role on the client
side (decisions/no-client-facing-surface).

Rejected: a networked VSR client library. It would impose a client protocol
the application owns.
