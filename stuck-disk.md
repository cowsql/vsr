# storage-step-down: a node with a stuck disk lets others lead

The plan of goal 441. It is a draft (DESIGN.md "Where a design goes"): each
change moves what it builds into the design tree, the decisions and the public
documents, in the present tense. Shapes the changes share are in
[contracts.md](contracts.md).

Facts are from the goal's branch at its start, main after goal 440
(8ff291c).

## 1. What is wrong today

1. **A primary whose disk hangs keeps leading.** Its STOREs never complete,
   so it commits nothing, yet `network_poll` (`src/protocol.c`) keeps sending
   COMMIT heartbeats and its backups never elect. The group answers nothing
   with two healthy nodes.
2. **A backup whose disk hangs stops taking input.** Its log cache fills with
   entries it can't store, and `normal_message` answers the next PREPARE
   `VSR_AGAIN`. The host's message queue then sits behind that PREPARE
   (`replica_step`, `src/io/loop.c`, skips the message segment), the
   primary's COMMITs with it, and the backup's election timer expires. It
   enters the next view in memory; it can't store that view, so it sends no
   START_VIEW_CHANGE (transition.md invariant 1). Once the disk works the view
   is stored, the call goes out, and the healthy primary is removed.
3. **A member that can't read churns views**
   (open/store-failing-read-churns-views). A cold read that fails for a
   passing reason is retried without limit, and every LOAD behind it waits,
   hot ones too (io/store.md "Failed operations of a running store"). A
   primary loading a lagging peer's entries sends that peer no heartbeat, so it
   elects; a member that can't read never gets to NORMAL in a view change that
   needs its log, and raises its view at each timeout; the others follow. A
   fetch that finds no server slot (`receive_fetch`, `src/transition.c`) is
   refused `VSR_AGAIN` and blocks every message behind it.
4. **A member cut off from the others raises its view at every view timeout**
   and stores a hard state each time (open/store-views-fill-log). With
   uncommitted entries nothing frees those records unless it can read and move
   its tail (decisions/uncommitted-tail-moves); a member that can't read fills
   its log. Its return removes a healthy primary.
5. **A primary with a full disk** (ENOSPC on its growth and on the clients file
   of a checkpoint) fills its log, can't take a checkpoint, and takes no
   request, while it keeps leading.

## 2. Concepts

Added: **waiting** (a replica's own report of what keeps it from its work),
**standing aside** (what a replica that can't use its disk does), and the
**called view** (the rule that bounds how far a member raises its view by
itself). Removed: none. The public type added is the set of `VSR_WAITING_*`
flags and the field `waiting` of `struct vsr_status` (contracts.md C1).

### 2.1 Waiting

A replica **waits for its disk** while one of these has lasted at least
`view_timeout_ns`:

- **STORE**: the oldest STORE it emitted is not yet safe. Safe is stored under
  `VSR_REPLICATED` and stored and synced under `VSR_DURABLE` (the meaning of
  `safe_sequence`), so a SYNC that hangs counts too. It counts from the STORE's
  emission.
- **LOAD**: a LOAD it emitted is still outstanding, whatever it reads (a
  client's record, log entries for a peer, a transfer's comparison, a fetch
  server's load, a tail move). It counts from that LOAD's emission. A LOAD that
  completes `RETRY` ends; the LOAD emitted again counts afresh.
- **ROOM**: it has had no room for an entry (`entries_left` is 0, ROOM of
  `include/vsr.h`) all along, and its checkpoint can't be taken: since the
  start of that time no checkpoint was published and a CAPTURE failed or a
  SNAPSHOT_SYNC ended `RETRY`. It counts from when the room went to 0, and
  afresh from each publication while the room stays 0 (as built;
  decisions/waiting-counts-op-age).

These are the flags `VSR_WAITING_STORE`, `_LOAD` and `_ROOM`. A fourth,
`VSR_WAITING_QUORUM`, is the primary's own: it is NORMAL and primary, it holds
a stable entry above its commitment, and its commitment hasn't advanced for
`view_timeout_ns` (counted from the later of the commitment's last advance and
the moment that entry became stable). Its commitment is the quorum-chosen
`desired_commit` (replication invariant 7), as built; a primary whose own hard
state isn't stored shows STORE instead.

A flag is set at the first poll or TIME at or past its onset and cleared as
soon as its cause is gone: the STORE is safe, the LOAD completed, room came
back or a checkpoint was published, the commitment advanced. While a flag's
onset is ahead and its cause holds, the onset is a deadline the core reports
(decisions/deadline-means-work): reaching it changes the status. A change of
`waiting` is a change of status: the step sets `STATE_CHANGED`, so the io host
emits a STATUS op.

A replica that waits for its disk (STORE, LOAD or ROOM) **stands aside**
(2.2). QUORUM alone doesn't make it stand aside (2.3).

Why `view_timeout_ns`: it is what a group already waits before it gives up on
a silent primary, so a primary stands aside about when a crashed one would be
replaced, and a disk that is slow for less than that changes nothing. No new
option.

Why op age and not the host's `waiting` errno: a hang has no errno; growth
failures set it while the log still has room and the group must go on
(`tests/integration/full_disk.c` `growth`); and under `VSR_REPLICATED` a STORE
that completes from memory is stored as far as the protocol is concerned
(decisions/store-completes-before-write). Why ROOM needs a failing checkpoint:
room 0 alone is also two short members that wait for each other, or a slow
checkpoint, where standing aside would only change views
(open/store-views-fill-log, decisions/full-log-takes-a-checkpoint).

What the replica waits for is in `vsr_status.waiting`; why, the errno, is the
store's `vsr_io_store_status.waiting`. `vsr_io_replica_status` gives both
("The status says what the replica waits for, and the errno").

### 2.2 Standing aside

A member that waits for its disk:

1. **Elects no one.** No election timer acts or is reported while it waits:
   neither a NORMAL backup's (`backup_elects`), nor a round's or a target's
   (`round_elects`). A timer that expired meanwhile acts at the first poll
   after the wait ends: a primary that died while the disk hung is replaced.
2. **Calls and votes in no view change.** `view_poll` does nothing while it
   waits: no START_VIEW_CHANGE, no DO_VIEW_CHANGE, and as the view's primary no
   voting round and no selection. It still records the calls it receives, and
   it still follows a higher view in memory (`enter_view`); that is not
   raising its view, and it can't call that view until the wait ends.
3. **As primary, falls silent and turns requests away.** It sends no PREPARE,
   COMMIT or START_VIEW, proposes nothing (no request, no read NOOP,
   `proposal_room`), and answers `VSR_REPLY_BUSY` to every request it holds
   that waits for a proposal or for its commitment (a route in DECIDE that
   would propose, or in WAIT) and to each new one. Routes whose LOAD is out
   keep waiting for it. Its backups elect after their view timeout. It stays in
   its view and state; once the wait ends it leads again, if it still is that
   view's primary.
4. **Keeps taking messages** (2.4), and as a backup acknowledges what it
   stores.

Safety: falling silent is always safe, at any moment; nothing here changes
what a vote or an acknowledgement needs to have stored, and a BUSY is not a
final answer (the client asks the same request again, and the client table
answers it once). Liveness: a member that can't store couldn't call anyway
(transition.md invariant 1); one that can store but not read would make a
new primary fetch from it, or select a history it can't load, and the view
change would time out (open/store-failing-read-churns-views). Standing aside
lets the others form a quorum without it, and with fewer than a quorum able to
work the group stands still.

### 2.3 Waiting for a quorum

A primary whose QUORUM flag is set answers BUSY to every request that waits
for a proposal or its commitment, and to each new one, and proposes nothing
new, until its commitment advances. It goes on sending heartbeats and
PREPAREs, and doesn't stand aside: its backups may be the ones that can't
store, and they elect no one; a primary that fell silent would only make them
change views once their disks work. With the room it reports so, "requests
get BUSY" while fewer than a quorum can store, whoever can't.

### 2.4 Messages are dropped, not refused

A MESSAGE the core can't act on now, for want of what only its disk or its
completions free, is consumed and dropped; the sender repeats it on its own
timer. Nothing is refused `VSR_AGAIN` for it, so the host's message queue
never sits behind it and COMMITs keep renewing the election timer:

- **PREPARE**: entries without a free cache slot (the slot's entry isn't
  stored) are not taken, as entries without room are not: the PREPARE is cut
  at the first such entry and `cut_until` is set, so a later PREPARE or COMMIT
  past the cut is no gap (`vsr_protocol_cut`). The primary sends them again
  after `retry_ns` from what the backup acknowledges. A PREPARE from the
  view's primary renews the election timer whether or not it was cut.
- **GET_STATE / GET_LOG**: with no free server slot, or no offer to make, the
  fetch is dropped; the fetching replica asks again after `retry_ns`.
- **READ_PROBE**: when its READ_ACK can't be emitted the probe is dropped;
  the primary probes again at its `retry_at`.

### 2.5 Heartbeats to a peer whose entries are loading

`network_poll` sends a peer a COMMIT heartbeat whenever no PREPARE can go to
it now, also while its next entries are being loaded or can't be loaded yet.
Its number is the smaller of `stable_commit` and what that peer has
acknowledged (`prepared`), so the peer holds it and sees no gap; it is what
`commit_sent` records. A primary that waits for its disk sends nothing (2.2):
the heartbeat goes out only while it still does its work, so a primary that
can't load is replaced once its LOAD is `view_timeout_ns` old.

### 2.6 The called view

A member raises its view by a timeout only if a quorum, itself included, has
called for the view it is in.

- A **view round** (`ROUND_VIEW`, no target) arms its election timer when it
  first holds START_VIEW_CHANGE from `q = count - faults` members, itself among
  them (`peers[].svc`), and not before. Until then it has no election timer
  (none is reported), stays in its view and repeats its call every `retry_ns`
  (`view_poll`'s retry), which stores nothing. Its own call counts only once
  its hard state for the view is safe, so a member that can't store never
  counts itself.
- Every other timer that raises the view keeps its rule: a NORMAL backup's,
  a catch-up's, a backup's transfer after START_VIEW, the new primary's
  transfer. Each runs in a view a quorum called for: a NORMAL view, one whose
  primary sent PREPARE, COMMIT or START_VIEW, or one where the primary counted
  `q` votes.
- `restart_selection`'s move to the next view is no timeout and is unchanged
  (the primary had `q` votes).

What it bounds: a member that hears nobody goes at most one view past the
last view a quorum called for, and stores the hard state of that one view.
Nothing else it does stores anything while it hears nobody. A cut-off member
therefore stores a bounded number of records however long it is away, needs
no tail move and never fills its log. A cut-off NORMAL primary has no election
timer: it stays NORMAL in its view and stores nothing, while the others move
once past it; healed, it follows their view. As built (tests/regression/
called_view.c, 5,000 view timeouts cut off): a backup ends exactly one view
up with 1 STORE, a primary in its view with none; over the simulation
(`full_disk` cut, 2,000 view timeouts) +1 view and +1 `stored_sequence` in
both modes; the others' view rose at most once in every case.

Liveness, case by case (the cases goal 441's requester asked to check):

- **Members in different views.** START_VIEW_CHANGE of a higher view moves a
  member to it (unchanged), so the calls of connected members bring them all
  to the highest view among them, where each holds the others' calls.
- **A primary that dies after the quorum called.** The round holds `q` calls,
  its timer runs, and at its expiry the members go to the next view, whose
  primary is another. Members that missed a call follow the higher view's
  calls.
- **Lost calls.** Calls repeat every `retry_ns` until the round ends, so a
  fair network delivers them.
- **`f = 0`.** `q` is every member: a group of one is its own quorum and
  behaves as before; a larger one needs all its members, as every decision of
  it already does.
- **Witnesses.** They call and count toward `q`, and never lead: a quorum of a
  witness and a full member moves past a view whose primary is a dead full
  member.
- **Catch-ups and transfers.** They raise the view by their own timers only
  from a called view, so at most once; from there the rule above holds.
- **Recovery, warm-up, epoch transfer.** They have no election timer. A
  RECOVERING member counts no calls, but `q` others can still form a view.
- **A member that comes back.** Its call for its one view past the group's
  moves the group to that view once: a healthy primary is removed at most once
  per return, and the group then holds `q` calls and goes on.

Why not time it from entering the view, as before: a timer that expired while
the round lacked a quorum would move the member on at once when the quorum
arrives, and abort the view change the quorum just called.

## 3. The io store: hot loads pass a cold read

A LOAD whose records are all in the tail ring is answered as soon as a lease
and a slab are free, whatever is ahead of it in the queue: a cold read in
flight, or one that waits out a failure. Cold loads keep their FIFO order among
themselves, and still at most one cold read is in flight. A load resolved hot
whose records left the ring before it is built waits in the cold order like
any cold load. The core matches each completion by operation ID and relies on
no order between LOADs. As built (decisions/hot-loads-pass-cold-reads): no cold
read goes out while the first cold load, already read, waits for a lease (the
behaviour before, kept); a cold read may go out while a hot load ahead of it
waits for a slab; the reads' failure delay ends only on a successful read or
when the load whose read failed ends, not when a hot load passes it.

Why: the core loads a client's record for every request and log entries for
every lagging peer; with the records in memory none of that needs the disk.
Rejected: one queue per kind (a client's record can be cold too); answering
cold loads out of order (no gain, one read is in flight anyway).

## 4. The simulation: hanging one kind of record

`vsr_sim_disk_hang_ops(sim, node, ops)` hangs only the records of the node's
disk whose op is in `ops`, a set of `enum vsr_sim_disk_op` (0 ends the hang).
`vsr_sim_disk_hang(sim, node, hung)` is `vsr_sim_disk_hang_ops` with every op
or none. Otherwise a hang behaves as documented at `vsr_sim_disk_hang`
(contracts.md C4).

## 5. What the tests show

Every change keeps the owner's rules for checking (contracts.md "How changes
check").

- **Core, scripted, in the in-memory host** (`tests/lib/memory_cluster.h`,
  effects held by not executing them): each flag's onset and end, its
  deadline and `STATE_CHANGED`; a backup with held STOREs keeps taking COMMITs
  and leaves the view alone once they complete; a primary with held STOREs or
  LOADs falls silent after `view_timeout_ns`, answers BUSY, and another takes
  over; with STOREs held on all members the views move by at most one and
  writes resume once they complete; a cut-off member over many thousands of
  view timeouts.
- **Over the simulation with real engines and stores**
  (`tests/integration/full_disk.c`), in both durability modes: a hang, ENOSPC
  and EIO on a backup (the group keeps answering), on the primary (another
  takes over), on all nodes (views move by at most one, writes resume, BUSY is
  answered, causal reads are answered); a backup that heals leaves the view
  alone; reads that hang or fail with EIO alone, on the primary with a lagging
  backup and on a backup (the group answers again after at most a few view
  changes, and the views then stay still); a member cut off with uncommitted
  entries.
- **"The view moves by at most one"** counts from when fewer than a quorum can
  store, as the goal's Change says ("While fewer than a quorum can store"). Under
  `VSR_DURABLE` that is from the fault's start. Under `VSR_REPLICATED` a STORE
  completes from memory until `write_behind_bytes` are unwritten
  (decisions/store-waits-for-disk), and a member whose STOREs complete can
  store: until the members' write-behind is full the group may work, and may
  change its primary, from memory. The tests measure from the moment at least
  `count - q + 1` members report `VSR_WAITING_STORE`, and keep
  `write_behind_bytes` small.

## 6. Records

- Closed: open/store-failing-read-churns-views, open/store-views-fill-log
  (its cut-off member by 2.6, its member that can't read by 2.2), and
  open/handoff-refuses-discovery (by 2.4: a fetch with no offer is dropped,
  not held; its regression test passes and leaves XFAIL_TESTS).
- Met, not fixed: dropping a fetch with no offer shifts
  `cluster_late_membership`'s schedule, so seed 2424 reaches
  open/removed-donor-left-behind (a removed witness waits in TRANSFERRING).
  The seed becomes a second Replay of that record. No window of five seeds in
  2418..2422 reaches no open problem (2421 under `VSR_REPLICATED` meets
  open/epoch-transfer-needs-normal-donor, also before this goal, and becomes
  its second Replay), so the default run is two seeds from 2422 (2422 durable,
  2423 replicated), still one that fails without `vsr_transition_boot_missing`
  as tests/README asks. The fix needs a change to the epoch protocol
  in `src/epochs.c`, outside this goal (the owner's rules: record what a test
  hits; don't go looking for unrelated bugs).
- New decisions, one per rule, written by the change that builds it:
  `decisions/stuck-disk-stands-aside` (2.1 to 2.3),
  `decisions/messages-dropped-not-refused` (2.4),
  `decisions/view-called-by-quorum` (2.6), and for section 3 the new
  `decisions/hot-loads-pass-cold-reads` (written; `hot-load-copies` changed by
  one sentence).
- The called view's change (2.6) already removed the cut-off member from
  open/store-views-fill-log and rewrote `full_disk` `reads_case`: a member that
  can't read and hears nobody no longer drives views, so that case no longer
  churns, and the record's "two short members" has no reproducing test.
- As built, the standing-aside change deleted both open records. What stays is
  a limit, not a disagreement: a member that can't checkpoint or read stores
  one record per view the group moves to. Since views now stand while it waits,
  that is bounded by the group's view changes. It is stated in the "Known
  limits" of docs/design/io/store.md, io/store-room.md and io/store-format.md,
  with no open record. The io/store.md bullet now reads: failing cold reads
  hold cold loads; after the view timeout the member stands aside; the others
  lead after one view change, and views stand.
- As built, 2.2 also: client queries are not turned away (they propose
  nothing); a linearizable read waiting for its NOOP keeps waiting (the NOOP
  is declined, no BUSY); the 2.5 cap applies only while the peer's next entry
  is neither cached nor loadable. `start_view_poll`'s aside guard is defensive:
  no test bites it. docs/vsr-api.md's "Ownership and resource accounting" body
  moved to docs/vsr-api-ownership.md to stay under 40 KiB.
- As built, the end-to-end checks (section 5) passed against the code with no
  code fix, and found no disagreement with this design. They stay in
  `tests/integration/full_disk.c` (`stuck_check`, the `full` and `hot` cases,
  hung reads), not a new file: a split would copy its clients and world
  helpers. Answers during a fault count from the member's first waiting flag,
  not the fault's start. The backup-stillness check has no single code break
  that fails it; it was shown to run by inverting it once.
- Rejected, for the decisions' `Rejected:` lines:
  - Standing aside by moving to the next view: that needs a stored hard state,
    which a member that can't store doesn't have.
  - A separate option for the waiting threshold: `view_timeout_ns` already
    measures what a silent primary costs.
  - The store's errno in the ROOM event as the signal: hangs have none, and
    growth failures with room left must not stop a group.
  - Room 0 alone as waiting: two short members, or a slow checkpoint, would
    change views and spend their reserve.
  - Pre-vote (asking before raising a view): a new message, and a member must
    still store something to answer it; the called view needs nothing new on
    the wire.
  - Storing a view only when it differs from the stored one in more than its
    number: the records stop, but the view still runs away, and the return
    still removes the primary, as often as the member was away.
  - A growing back-off of the election timer: views still rise without bound,
    only slower.
