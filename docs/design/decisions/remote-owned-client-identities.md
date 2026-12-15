# The remote client owns its incarnation and request numbers

Governs: `include/vsr-client.h`, `src/client/client.c`
Formerly: 19

Submission is always local, a node submitting to its own replica, but the
incarnation ID and the request number belong to the remote client, not to
the node. The client chooses them, never reuses an incarnation, numbers its
requests monotonically, and retries an uncertain outcome with the identical
type and body under the same incarnation and number, changing only the
routing epoch. Its bookkeeping is `vsr-client.h`
(decisions/client-header-is-bookkeeping).

The contract retains every client's latest completed record through
checkpoints and reconfiguration forever and forbids ID reuse, so the client
index and every checkpoint grow by one record per incarnation: one per lane
for each client process start that does not resume its lanes from an
exported image.

Why: exactly-once across node failure requires it. Client X sends a write to
primary Y, Y submits it and crashes before replying; X finds the new primary
Z and retries. Z deduplicates only if the retry carries the incarnation and
number Y submitted, which Z can know only if X chose them; had Y chosen them,
the write would execute twice. The application's clients are long-lived
services such as database connections, so the growth is small.

Rejected: node-owned lanes with application idempotency keys. Growth would
be bounded by nodes times lanes, but the library's exactly-once would cover
node-level retries only, leaving retries across node failures to keys the
application retains itself. It stays the application's option if it ever
has short-lived clients.
