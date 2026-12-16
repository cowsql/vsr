# A member demoted before it became full never installs the epoch

Kind: bug
Affects: `src/epochs.c`

Replay: `./tests/fuzzy/cluster 2282 1 600 quiet 160`, which fails S6.

How it shows: a witness has the whole history through the boundary and no
work left, and stays TRANSITIONING in phase TRANSFERRING.

Why it happens: one epoch makes the witness a full member and the next
makes it a witness again, before it has installed the first. Its own role
never became full, so it keeps no application state and its applied position
is 0. `locally_installed` takes the role in the previous membership, which
is full, and waits for the application to reach the boundary. In seed 2282 the
next epoch removes the member instead of demoting it, to the same effect.

What would close it: wait for the application only when the member has one,
that is, when its own role is full.
