# A deposed primary can answer LIMIT to a request that was executed

Kind: bug
Affects: `src/protocol.c`, `src/client/client.c`

Found by reading the code; no test keeps it.

`LIMIT` is final: `include/vsr-client.h` says that the request will never
execute. `decide_route` gives it from the replica's own log and records, without
asking whether the replica still leads. A primary cut off from its group stays
NORMAL in its view, so this can happen:

1. A new client's request is executed by the primary of a later view, and the
   reply is lost.
2. The client tries again at the old primary, which it can still reach. That one
   knows no request of the client and its CLIENT_ROOM is 0, so it answers
   `LIMIT`.
3. The client reports a request that will never execute, though it did.

The refusal in `vsr_io_submit` has the same weakness, on any replica
(decisions/max-clients-admission).

To close it: have the primary confirm its view with a quorum before it answers
`LIMIT`, as a linearizable read does, or have the client take `LIMIT` as final
only when no earlier attempt of the request can have been accepted.
