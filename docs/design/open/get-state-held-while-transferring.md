# A member in a transfer holds every GET_STATE it gets

Kind: bug
Affects: `src/transition.c`

Replay: `./tests/fuzzy/cluster 156 1 600 quiet 160`, which fails S7.

How it shows: a member that is TRANSFERRING into an epoch neither takes nor
drops a GET_STATE. `vsr_step` returns `VSR_AGAIN` with the input unconsumed
for as long as the transfer lasts. A host that delivers messages in order
then delivers none behind it, the answer the transfer waits for included,
and one that retries at once, as `mem_cluster_run` does, spins.

Why it happens: the request handler returns `VSR_AGAIN` when
`offer_current` has no offer. That is right when an offer is about to exist,
but `offer_current` has none as long as the epoch's boundary is past the
member's commitment, and no operation of the member's is outstanding. A
RECOVERING member drops the same request.

What would close it: drop a discovery request that the member can't answer
until it has installed the epoch; the requester retries on its timer.
