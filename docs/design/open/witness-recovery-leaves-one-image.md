# A recovered witness can leave a committed prefix at one member

Kind: bug
Affects: `src/checkpoint.c`, `src/transition.c`

Replay: `./tests/fuzzy/cluster 32 1 600 quiet 221`. Seed 315 fails alike, and
so does seed 9476 at profile 128.

How it shows: after faults cease the group never commits again (S6). Each
view change selects an offer whose checkpoint no live member has an image
of. Its SNAPSHOT_FETCH fails, `restart_selection` starts over, and the next
view repeats it.

Why it happens, with three members, the last a witness, under
`VSR_REPLICATED`:

1. The primary and the witness commit a prefix. The other full member lags.
2. The witness loses its state and recovers from the primary. It restores
   the primary's checkpoint as its remote anchor, which names the prefix
   but holds none of it.
3. The primary loses its state. Nobody has the prefix: not the lagging
   member, nor the witness, whose log begins after the anchor.

Each loss alone is within `f = 1`, because the witness had finished its
recovery before the primary crashed. decisions/witness-restore-without-promises
argues that a witness that restores an anchor belonged to none of the
quorums that committed the anchored prefix. That doesn't hold for a witness
that lost its state: here it was in every one of them.

What would close it: a witness that lost its state doesn't count as
recovered, or doesn't replace its prefix, before `f + 1` full members cover
the anchor, without the deadlocks that decision rejected. The regression
test is the schedule above, over `tests/lib/memory_cluster`.
