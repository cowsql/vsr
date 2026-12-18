# The seeded I/O scheduler's warm start demands a checkpoint that may be deferred

Kind: gap
Affects: `tests/fuzzy/iocluster.c`

Under flag `1`, `tests/fuzzy/iocluster` commits 16 requests, hints a
CHECKPOINT to each member that published none, and fails the run unless every
member publishes one within 60 s of world time ([iocluster.md](../iocluster.md)).
But a capture waits for its resource baseline, and is deferred while that is
missing (decisions/capture-deferral-under-pressure). The group is idle by
then, so nothing overwrites the cached commands that hold the payload bytes,
and the hint stays deferred for good.

Flag `2` makes it possible: it sets `pinned_payload_bytes` to the least that
`vsr_layout` takes. Seen with a command of 57,768 bytes and a budget of
173,752, in a build whose engine limits had been edited: four of five members
had 69,292 bytes free, releasing every entry that may be evicted gave 66,804
more, and the capture needs 173,560.

Replay: `./tests/fuzzy/iocluster 5 1 200 quiet 1727`, whose warm start ends with
every member NORMAL at op 16 and no checkpoint: commands of up to 61,384 bytes
and a budget of 184,600.

What would close it: a warm start that goes on committing small requests
until every member has published a checkpoint, or one that demands it only
where the budget always lets an idle member capture.
