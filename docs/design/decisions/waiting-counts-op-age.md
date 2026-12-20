# A replica reports what it waits for by the age of its causes

Governs: `src/protocol.c`, `src/core.c`, `src/checkpoint.c`, `include/vsr.h`

`vsr_status.waiting` holds a flag for each cause that has lasted
`view_timeout_ns`: STORE, the oldest STORE emitted and not yet safe, counted
from its emission; LOAD, the oldest LOAD outstanding, counted from its
emission; ROOM, no room for an entry while a CAPTURE fails or a SNAPSHOT_SYNC
ends `RETRY`, counted from when the room went to 0 or a checkpoint was last
published; QUORUM, a NORMAL primary's stable entry above a commitment that
hasn't advanced, counted from the later of its last advance and that entry
becoming stable. Each is cleared as soon as its cause is gone. While its cause
holds and the flag isn't set, its onset is a deadline
(decisions/deadline-means-work).

RECOVERIES uses the same onset threshold, but is a warning rather than a
wait. Its cause is evidence of more than `f` current members needing quorum
recovery ([recovery.md](../core/recovery.md) "Suspected group loss").
It never changes which work the replica does.

Why `view_timeout_ns`: it is what a group already waits before it gives up on
a silent primary, so a replica that waits for its disk says so about when a
crashed one would be replaced, and a disk that is slow for less than that
changes nothing. No new option.

Why the age of operations, and not the store's errno: a hang has no errno; a
failed growth sets one while the log still has room and the group must go on;
and under `VSR_REPLICATED` a STORE that completes from memory is stored as far
as the protocol is concerned (decisions/store-completes-before-write). The core
sees every operation it emits and every completion, so it needs no word from
the host.

Why ROOM needs a failing checkpoint: room 0 alone is also two short members
that wait for each other, or a checkpoint that is slow, where a replica that
stood aside would only change views (decisions/full-log-takes-a-checkpoint). A
publication restarts the count, as it is what makes room: a host that still
reports 0 after it, with checkpoints failing again, is waited for once more.

Rejected:

- A separate option for the threshold: `view_timeout_ns` already measures what
  a silent primary costs.
- The store's errno in the ROOM event as the signal: hangs have none, and
  growth failures with room left must not stop a group.
- Room 0 alone as waiting: two short members, or a slow checkpoint, would
  change views and spend their reserve.
- Counting ROOM only from when the room went to 0, with no restart at a
  publication: a host whose disk stays full after one checkpoint would never be
  reported, however its later checkpoints fail.
