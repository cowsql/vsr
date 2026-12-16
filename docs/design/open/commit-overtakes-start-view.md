# A COMMIT that overtakes its view's START_VIEW fences the member

Kind: bug
Affects: `src/transition.c`

Replay: `./tests/fuzzy/cluster 245 1 600 quiet 221`. Seeds 1046 and 2633
fail alike.

How it shows: a healthy member latches `VSR_FAILURE_INVARIANT` in
`select_best`, called from `receive_start_view`.

Why it happens: the primary of a new view sends START_VIEW, then commits
further entries and sends COMMIT. A member still changing to that view gets
the COMMIT first, which raises `committed_floor` to its position. The
START_VIEW then offers a log that ends at or below the floor, and
`select_best` takes `best.log_end <= committed_floor` for a contradiction. It
is only an older message of the same primary. No crash or lost state is
needed, only reordering.

What would close it: drop a START_VIEW whose log ends at or below what the
member knows committed, and let the member ask the primary for a newer one.
The regression test delivers the two messages in that order.
