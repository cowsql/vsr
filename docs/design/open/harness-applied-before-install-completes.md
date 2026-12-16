# The cluster host refuses a reset that has run but not completed

Kind: bug
Affects: `tests/lib/memory_cluster.c`

Replay: `./tests/fuzzy/cluster 418 1 600 quiet 160`.

How it shows: `mem_cluster_check` fails on `status.applied <=
node->applied`.

Why it happens: a SNAPSHOT_INSTALL takes the application back, to an older
image or to the start. The scheduler runs an effect and completes it in
separate actions. Between the two the host's application is already at the
older position, and the replica, which hasn't got the completion, still
reports the old one.

What would close it: skip the comparison while a SNAPSHOT_INSTALL has run
and its completion is outstanding.
