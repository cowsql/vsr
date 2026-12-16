# A transfer that makes progress renews its election timer

Governs: `src/transition.c`

A catch-up, and a backup's transfer after START_VIEW, restart their election
timer when they take the primary's answer (the offer they select, or a
chunk), and on a PREPARE or COMMIT of their view from its primary while
neither a discovery nor a chunk request is out. Nothing else renews it
within a round; a transfer that restarts selection begins a new catch-up,
with a new timer. A new primary's own transfer keeps the timer it started
with.

Why: one replica that has far to catch up must not interrupt a primary that
serves the others, and a transfer can take many times `view_timeout_ns`.
Between two chunks the replica may spend longer than that on a single STORE,
checkpoint FETCH, INSTALL or replay, in which it asks the primary for
nothing. The primary's heartbeats cover that time, and stop when it dies.
While a request is out, only its answer counts, so a primary that sends
heartbeats but does not serve is still replaced. A new primary's transfer
is different: the group has no primary until it ends, so it stays bounded.

Rejected:

- Discovering again at the timeout instead of starting the next view. When
  the primary has died, a replica that only asks it again adds nothing to
  the election that replaces it, and the group may need its vote.
- Renewing on every PREPARE or COMMIT, with a request out too. A primary
  that never answers the request would keep the replica out of the group for
  ever.
- Counting the replica's own completions as progress. They say nothing
  about the primary, and a single long operation has none.
- A separate, longer timeout for transfers. No value is right for every
  checkpoint size, and a dead source would go unnoticed for that long.
