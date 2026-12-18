# A member that waits for its disk stands aside, and a primary without its quorum turns requests away

Governs: `src/protocol.c`, `src/transition.c`

A member waits for its disk while `vsr_status.waiting` names STORE, LOAD or
ROOM (`vsr_protocol_aside`): its oldest STORE not yet safe, or a LOAD still
out, for `view_timeout_ns`, or no room for an entry all that time while its
checkpoint fails (decisions/waiting-counts-op-age). Such a member stands aside:

- **It elects no one.** No election timer acts or is reported: neither a
  NORMAL backup's, nor a view round's, a catch-up's or a target's. A timer that
  expired meanwhile acts at the first poll after the wait ends, so a primary
  that died while the disk hung is replaced then.
- **It calls and votes in no view change.** `view_poll` does nothing: no
  START_VIEW_CHANGE, no DO_VIEW_CHANGE, and as the view's primary no voting
  round and no selection. It still records the calls it receives and follows a
  higher view in memory; that raises no view by itself.
- **As NORMAL primary it falls silent and turns requests away.** It sends no
  PREPARE, COMMIT or START_VIEW, proposes nothing (no request, no read NOOP),
  and answers `VSR_REPLY_BUSY` to each new request, to a route that would
  propose or wait for an entry already in the log, and to a route waiting for
  its commitment. A route whose LOAD is out keeps waiting for it. It stays in
  its view and state, and leads again once the wait ends if it still is that
  view's primary.
- **It keeps taking messages**, and as a backup acknowledges what it stores
  (decisions/messages-dropped-not-refused).

A NORMAL primary whose QUORUM flag is set (a stable entry above a commitment
that hasn't advanced for `view_timeout_ns`) proposes nothing and answers BUSY
the same way until its commitment advances, and goes on sending PREPAREs and
heartbeats. QUORUM alone is no wait for the disk.

A primary sends a peer whose next entries it is loading, or can't load yet, a
COMMIT heartbeat with the lesser of `stable_commit` and that peer's `prepared`,
recorded in `commit_sent`: the peer holds it, sees no gap and doesn't elect.
Since a primary that waits for its disk sends nothing, one that can't load is
replaced once its LOAD is `view_timeout_ns` old.

Why: a primary whose disk hangs commits nothing, yet its heartbeats kept its
backups from electing, so a group with two healthy members answered nothing.
A member that can't read made a new primary fetch from it, or selected a
history it couldn't load, so each view change timed out and the views changed
without end, a hard state stored each time. Falling silent is safe at any
moment: nothing here changes what a vote or an acknowledgement needs to have
stored, and BUSY is no final answer (the client asks again, and the client
table answers it once). A member that can't store couldn't call anyway
(transition.md invariant 1). Standing aside lets the others form a quorum
without it; with fewer than a quorum able to work the group stands still and
answers BUSY. `view_timeout_ns` is what a group already waits before it gives
up on a silent primary, so a stuck primary stands aside about when a crashed
one would be replaced, and a disk slow for less than that changes nothing. A
primary waiting for its quorum doesn't stand aside: its backups may be the ones
that can't store, they elect no one, and a primary that fell silent would only
make them change views once their disks work. Op age is the signal and not the
host's errno: a hang has no errno; growth failures set one while the log still
has room and the group must go on; and under `VSR_REPLICATED` a STORE that
completes from memory is stored as far as the protocol is concerned
(decisions/store-completes-before-write). ROOM needs a failing checkpoint
because room 0 alone is also two short members that wait for each other, or a
slow checkpoint, where standing aside would only change views
(decisions/full-log-takes-a-checkpoint). The heartbeat to a loading peer
carries only what it holds because a COMMIT past its log is a gap, which
starts a catch-up.

Rejected:

- Standing aside by moving to the next view: that needs a stored hard state,
  which a member that can't store doesn't have.
- A separate option for the waiting threshold: `view_timeout_ns` already
  measures what a silent primary costs.
- The store's errno in the ROOM event as the signal: hangs have none, and
  growth failures with room left must not stop a group.
- Room 0 alone as waiting: two short members, or a slow checkpoint, would
  change views and spend their reserve.
- A primary waiting for its quorum falling silent too: its backups, which may
  be the ones that can't store, would change views once their disks work, and
  remove a primary that was never at fault.
- No heartbeat while a peer's entries load, as before: the peer elected while
  the primary still worked.
