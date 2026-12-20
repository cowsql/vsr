# A backup that dropped entries for lack of room waits for the resend

Governs: `src/protocol.c`, `src/transition.c`

A backup takes the part of a PREPARE that it has room for and drops the rest
(decisions/host-reports-room). Later messages then lie past its log's end: a
COMMIT, or a PREPARE of the entries that follow. Without more they would show a
gap and start a catch-up (decisions/catchup-keeps-vote). For `view_timeout_ns`
after the last PREPARE it cut they don't (`cut_until`): the backup ignores a
PREPARE past its log, and takes a COMMIT up to its log's end.

Why: the primary sends what the backup didn't acknowledge again after
`retry_ns`, so nothing is lost, and each resend that is cut again starts the time
anew. A catch-up would leave NORMAL and fetch the very entries there is no room
for.

The time ends because a primary that has trimmed those entries sends them no
more, only COMMITs. Then a catch-up is the way out: it takes the primary's newer
checkpoint, which is also what frees a witness's log.

A primary with steady traffic re-arms a peer's retry with each PREPARE, so it may
not resend within that time. The catch-up then fills the gap too.

Rejected:

- No gap for as long as the backup is short of room. A witness has no checkpoint
  of its own, so once the primary trimmed past its log it would wait for ever.
- A catch-up at once, as for lost messages. A short backup would leave its view
  at the next heartbeat after the group committed without it.
