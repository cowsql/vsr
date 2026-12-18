# Nothing limits the checkpoints of a transfer that stays short of room

Kind: gap
Affects: `src/checkpoint.c`, `src/transition.c`

In normal work a replica short of room takes at most two checkpoints before the
host reports room again (decisions/full-log-takes-a-checkpoint). `relief_due`
applies that limit in state NORMAL alone. A transfer takes one whenever it has
applied something since the last.

It shows when a member's log is full of entries that its source hasn't committed
yet, they hold nearly every segment, and the source commits them a few at a time,
more slowly than the member asks (about once in two `retry_ns`). Each round then
replays those few and publishes a checkpoint that frees no segment. Its PUBLISH
and TRIM come out of what the host keeps back for two checkpoints. After enough
such rounds the log takes no STORE, and the host fences the replica. That needs a
log that is small beside what a primary may have uncommitted, and slow disks on
the other members. It was read in the code; no test shows it.

The limit of normal work doesn't fit as it is. It waits until everything in the
log is applied, and here that may need this member: if the source can't commit the
rest without it, both wait for ever.

To close it: a limit that still lets the transfer end when the source's
commitment stands still, or a host that counts these records for each entry that
isn't committed yet.
