# A promoted witness waits for a checkpoint that reaches its log

Governs: `src/transition.c`, `src/checkpoint.c`

A witness that an epoch makes a full member needs a donor's checkpoint for the
application's state, and then its own or the donor's entries from there on. It selects
only an offer whose checkpoint reaches the start of its own log: `checkpoint.op + 1 >=
log_begin`. An offer without a checkpoint starts the application at genesis, and the
witness selects one only if it has no anchor. While a TRIM or an anchor of its own is
still under way, it selects none. In an epoch transfer it passes over any other offer
and asks the next full member. In a quorum recovery, where only the primary offers, it
stays RECOVERING and asks again.

So that such a checkpoint comes to exist, a full member takes one when it is asked.
An installed full member that gets a discovery GET_STATE or a RECOVERY from a peer
which its group names as full, while its newest checkpoint is older than the epoch's
boundary, asks itself for a checkpoint, as a CHECKPOINT event would. It may take this
one while it changes view too, once nothing of its own is left to apply.

Why:

- A witness trims its log up to an anchor that `f + 1` full members hold. Another
  full member's checkpoint can be older. With that one the entries between it and the
  anchor are missing, and a log has no gap.
- A log that begins at op 1 isn't enough for an offer without a checkpoint: the
  witness may have crashed between its anchor and the TRIM. As a full member it then
  trims up to that anchor, before the application has read those entries.
- The anchor is never past the boundary of the epoch that promotes the witness. So a
  checkpoint at the boundary or later always reaches.
- The members that hold the anchor may have retired by then: the new group gets ready
  without the promoted witness. An idle group takes no checkpoint by itself, so
  passing over offers alone can wait for ever.
- The group may need the promoted witness for its view change, which is why the
  checkpoint can't wait for NORMAL.
- It costs at most one checkpoint for each full member and epoch, and only if a full
  member asks for a history, whose copy then starts at the boundary, or asks its seed
  for a later epoch (decisions/restarted-replica-asks-its-seed), which is the same
  request and copies nothing.

If a capture is deferred for lack of memory
(decisions/capture-deferral-under-pressure), the witness waits as long as the capture
does.

Rejected:

- Restoring the older checkpoint and replacing the whole log. The witness may be one of
  the few that hold the entries past the anchor, and would drop them before it had
  them again. Its commitment would also go back.
- Having the witness name its log's start in the request. It needs a new meaning of a
  wire field, and the boundary says as much.
- Taking a checkpoint at every boundary. Most epochs admit a learner that has
  followed the group and copies nothing.
