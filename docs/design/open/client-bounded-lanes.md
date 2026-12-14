# No bounded-lane client for short-lived clients

Kind: gap
Affects: `include/vsr-client.h`, `src/client/client.c`

The client bookkeeping uses remote-owned identities: a client process start
that does not resume its lanes from an exported image opens new
incarnations. The cluster keeps the latest record of every incarnation
forever, so the client table grows by one record per lane for each such
start (`include/vsr-client.h`). That suits long-lived clients such
as database connections. An application whose clients live for a short
time would grow the table without bound.

An alternative would close it: node-owned lanes, bounded by nodes times
lanes, plus application idempotency keys for retries across node failures.
The application must provide it, if it ever needs it.
