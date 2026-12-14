# A route decision can compare a request with an older entry and answer INVALID

Kind: bug
Affects: `src/protocol.c`

`decide_route` merges what it knows of a client into the latest known
request `latest` and its op. It first scans the log cache, keeping in
`known` the last entry of the client whose request number is at least
`latest`. Then waiting routes and the client cache may raise `latest`
further, but they leave `known` as it is. Reply rule 3 ("a known pending
match waits, or replies INVALID if its contents differ") then compares the
route's request with `known` whenever `known` is set. When the client cache
raised `latest` to the route's own request number, `known` is an older
request of the same client. Its request number differs, so
`vsr_request_equal` fails, and the route replies INVALID to a request
whose contents match.

The code reaches this when the client cache knows request `n` but neither
the log cache nor the route's REQUEST load has it, while the log cache
still holds the client's request `n - 1` (at or above what the loads
found). One way there, not reproduced by any test:

1. A primary routes request `n`. Its REQUEST load, naming the stored
   revision, is issued before `n` exists anywhere.
2. A view change with no truncation makes the replica a backup. Routes in
   CLIENT, REQUEST or DECIDE survive it, and the history generation does
   not change.
3. The new primary proposes `n`. The backup admits it, which records `n` in
   the client cache. The backup then stores it, and cache pressure evicts
   it while `n - 1` stays cached.
4. The REQUEST load completes from the older revision, without `n`.

A replica that stays primary does not reach this. Only a route for `n`
proposes `n` there, and a second attempt of `n` shares that route.

It is closed when rule 3 compares contents only with an entry of the
route's own request number (or with nothing, when no such entry is at
hand), and a test drives the sequence above.
