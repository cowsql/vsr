# A call for its own view stops a member's catch-up

Kind: bug
Affects: `src/transition.c`

Replay: `./tests/fuzzy/cluster 124504 1 600 quiet 12`, which fails S6. It is
one of four failures in 330,000 seeds of that profile, and uses no membership
change and no late vote. Seed 4492 at profile 221 ends alike in view 3.

How it shows: the primary stays NORMAL in view 0 while the four other
members stay VIEW_CHANGE in view 0 for good.

Why it happens: a member that lags behind its primary starts a catch-up
(`begin_discovery`) and waits for a NEW_STATE. A START_VIEW_CHANGE of the
same view, from another member in the same position, makes it call
`enter_view`, which replaces the catch-up round by a view round. The
NEW_STATE that arrives no longer matches a round and is dropped. The
members keep doing this to each other: each retry sends both messages again.
No view completes either, because the primary is NORMAL in it.

What would close it: a START_VIEW_CHANGE for the view a member is catching
up in leaves the catch-up alone, or the primary of that view answers it
with a START_VIEW.
