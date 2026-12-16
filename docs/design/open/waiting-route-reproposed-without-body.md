# A restored checkpoint can make a waiting request be proposed without its body

Kind: bug
Affects: `src/protocol.c`, `src/checkpoint.c`, `src/transition.c`

Replay: `./tests/fuzzy/cluster 23806 1 600 quiet 128`. The seed fails with
and without the checks on late votes.

How it shows: a healthy primary latches `VSR_FAILURE_INVARIANT` in
`store_poll`, when it copies the APPEND it has built. The same route can crash
the replica instead: `./tests/fuzzy/cluster 301 1 600 quiet 160` ends in a
segmentation fault, as `decide_route` compares a new request with the body
that is gone.

Why it happens:

1. A primary proposes a request. Its route waits for the entry's op
   (`VSR_ROUTE_WAIT`), and once the entry is stored `routes_poll` gives up
   the payload and clears `request.body`.
2. The view changes, and the member restores another member's checkpoint at
   or past that op. The prefix the checkpoint covers may hold another entry
   there. `reject_discarded_routes` is called for the entries that a
   transfer replaces past the checkpoint, not for those it covers.
3. The restore raises `clients_stored` to the checkpoint, so the route goes
   back to `VSR_ROUTE_CLIENT` to read its result. The client record doesn't
   have the request's number, because it never committed.
4. The member is primary again, takes the route for a new request and
   proposes it, with no body.

What would close it: a restore rejects the routes that wait at or below its
checkpoint like those past it, except where the client record answers them,
or a route without its body is never proposed.
