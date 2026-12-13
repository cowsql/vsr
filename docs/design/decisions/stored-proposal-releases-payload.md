# A waiting request releases its payload once its append is stored

Governs: `src/protocol.c`

A route in WAIT holds its request's payload lease only until the APPEND
carrying the proposal is stored. The route releases the lease once the
proposal's op is below `stable_end`, or below `written_end` with a cached
slot whose transaction is stored, whether or not the cache still holds the
entry. From then on the indexed store owns the entry, and the route keeps
only the request's identity.

Why: the payload is needed only until the store has the entry. If a primary
kept the payload until the proposal was decided, a primary demoted with
proposals in flight would pin every such payload through the view change.
At the documented minimum payload budget those pins leave no room for the
transfer chunks and comparison loads the view change needs, and nothing can
free them, since a demoted primary answers those requests only after the
view change. The comment on the WAIT case in `routes_poll` states this, and
`tests/regression/view_change_minimum.c` reproduces it.

Rejected: releasing on seeing the proposal's cache slot stored. With a
one-slot cache the next proposal takes that slot first, so the route never
sees it stored and keeps the payload pinned.
