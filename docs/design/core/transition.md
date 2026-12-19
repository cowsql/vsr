# View change, recovery and state transfer

Covers: `src/transition.c`, `src/transition.h`
Contract: `include/vsr.h`; docs/protocol.md "Authority and quorums", "Preparation and view change", "Restart and persistence", "Epoch handoff and witnesses", "Checkpoints and immutable offers"; docs/vsr-api.md "Log and checkpoint transfer"
Tests: `tests/unit/inline_members.c`, `tests/integration/view_change_edges.c`, `tests/integration/transitions.c`, `tests/integration/offers.c`, `tests/integration/lifecycle.c`, `tests/integration/transfer_audit.c`, `tests/integration/epochs.c`, `tests/regression/anchor_behind_applied.c`, `tests/regression/compare_load_order.c`, `tests/regression/witness_prefix.c`, `tests/regression/transfer_anchor.c`, `tests/regression/recovery_coverage.c`, `tests/regression/recovery_into_handoff.c`, `tests/regression/epoch_announcement_recovery.c`, `tests/regression/review_epoch_recovery_vote.c`, `tests/regression/learner_follows.c`, `tests/regression/learner_restart.c`, `tests/regression/boundary_from_view_change.c`, `tests/regression/donor_changes_view.c`, `tests/regression/view_change_minimum.c`, `tests/regression/held_store_deadline.c`, `tests/regression/late_vote.c`, `tests/regression/stranded_handoff.c`, `tests/regression/recovery_before_boundary.c`, `tests/regression/admitted_recovery.c`, `tests/regression/learner_settles.c`, `tests/regression/seeded_recovery.c`, `tests/regression/witness_recovery.c`, `tests/regression/restart_without_refill.c`, `tests/regression/called_view.c`, `tests/regression/called_catchup.c`, `tests/regression/recovery_below_view.c`, `tests/regression/commit_before_start_view.c`, `tests/regression/hard_state_continues.c`, `tests/regression/stuck_disk.c`, `tests/regression/check_epoch_in_handoff.c`, `tests/integration/full_log.c`, `tests/fuzzy/cluster.c`

## Purpose

The transition module moves a replica between histories. It runs every
path that ends with the replica holding a log it did not build itself by
following PREPAREs:

- the view change, which picks the history of a new view;
- quorum recovery, after state loss or a replicated-mode restart, and the round
  in which a learner settles the one it owes;
- discovery: catch-up of a backup that missed messages, warm-up of a
  learner, and the transfer that installs a new epoch;
- state transfer, which installs a selected history: checkpoint, log
  suffix, commitment, replay;
- the fetch server, which answers other replicas' transfers from immutable
  offers;
- boot restore, which brings a durable restart back to the state its hard
  state records.

It is an extension of the core: `src/extension.c` calls it, and it acts
through the replication module's log, stores and sends. What the protocol
promises on these paths is the public contract:
[protocol.md](../../protocol.md) "Preparation and view change", "Restart
and persistence", "Epoch handoff and witnesses" and "Checkpoints and
immutable offers"; [vsr-api.md](../../vsr-api.md) "Log and checkpoint
transfer" gives the message forms; [model.md](../model.md)
"Replication and recovery" gives the durability policies. This doc says how
the code keeps those promises; [recovery.md](recovery.md) has quorum recovery
and boot restore, and [transfer.md](transfer.md) discovery, state transfer and
the fetch server.

## Invariants

1. A replica sends START_VIEW_CHANGE or DO_VIEW_CHANGE, counts its own
   vote, or sends a recovery or discovery request only while its hard state
   is safe (`hard_safe`: one has been issued, it is not dirty, and
   `safe_sequence` is at or past its sequence).
   The one exception is the discovery of a replica with no store whose seed
   names a later epoch (`uninitialized_hint`), which has nothing to fence.
   Entering a view or a recovery marks the hard state dirty, so the new
   view fence or RECOVERING record is safe before the first vote.
2. Selection ranks offers by `last_normal_view`, then `log_end`, then the
   lower source ID, and tracks a committed floor: the greatest committed
   position seen in any offer, gap message, epoch boundary or local state. Each
   epoch transfer forgets what earlier offers said.
   A selected log whose end does not pass the floor fails the replica with
   `VSR_FAILURE_INVARIANT` (`select_best`).
3. A committed entry is never truncated or replaced. Drain truncates no
   stored entry; a chunk entry that differs from a local entry at or below
   `stable_commit` fails the replica; an append whose first entry is at or
   below `stable_commit` fails it too.
4. A local suffix is truncated only from its first entry proven different
   from the selected history, or past the selected log end. Each truncation
   goes in one store transaction with the hard state, and with the new
   entries when it replaces some and there is room for them.
5. A fetched chunk is taken only if it answers the outstanding fetch: same
   source, nonce and `first`; exactly the selected offer's metadata
   (`same_offer`); `first < next <= end`; consecutive ops; and within the
   request's entry and byte limits.
6. An offer slot is immutable while used: its revision, metadata, epoch and
   checkpoint are copies taken once. Its revision is kept from RECLAIM
   (`vsr_transition_min_sequence`), and on a full member its checkpoint
   image stays pinned, until the slot is released. Short of
   `vsr_transition_stop`, a slot with references is never released or
   reused. A target selected from the replica's own offer keeps that
   revision from RECLAIM too, while it is active.
7. An offer is made only from a settled local state: the epoch boundary
   committed, the hard state safe, the checkpoint revision reconciled, and
   `stable_end == written_end == log_end`.
8. Only a ready NORMAL member answers RECOVERY, a learner's too, and only the
   primary's response carries an offer. A RECOVERING replica answers no discovery.
9. Recovery selects only when `q` other members of the current membership
   have answered in one view, the primary of that view among them, and the
   best offer is that primary's. The view is at or above the replica's
   `last_normal_view`, but may be below its stored view, which it keeps until
   then (decisions/recovery-takes-the-told-view). The replica stays owed a quorum recovery
   (`quorum_recovery`) until such a recovery completes, or until it settles the
   debt as a learner: by the same answers, and a history that holds no RECONFIGURE of
   the epoch to its end (decisions/learner-settles-its-debt). No recovery completes in an
   epoch whose recovered log ends in a RECONFIGURE of that epoch, committed
   or not. A replica that the current group names as a witness also waits until
   `f + 1` full members hold the offer's checkpoint prefix
   (decisions/witness-recovers-after-full-members). Every hard state records
   the debt (`recovery_owed`), and a learner can owe one too
   (decisions/lost-learner-recovers-by-quorum).
10. A replica becomes NORMAL after a transfer only once the selected log is
    stable to its end, the committed floor is stable, a full member has
    applied and stored client results as far as `replayed` asks, and a
    NORMAL hard state with `last_normal_view = view` is safe. A full member
    short of room has first published a checkpoint of what it applied
    (decisions/full-log-takes-a-checkpoint).
11. Application is fenced during a transfer until its replay phase, and
    during boot restore until the snapshot install has started and the
    checkpoint module is idle (`vsr_transition_apply_allowed`). The one
    exception is a fetch that stops for lack of room (`target_starves`). It may
    apply through `stable_commit`, which is below the fetch position then, so
    nothing that the transfer may still replace is ever applied. Once there is
    room the fence is back.
12. Entering an epoch ends every round of the old one: votes, the best
    and local offers, the target, and pending START_VIEW and PREPARE_OK
    sends are dropped; the committed floor carries over.
13. Each lease, offer reference and checkpoint pin taken here is released
    once, by whichever ends its use: the completion of the operation that
    carries it, the end of the phase or round that holds it
    (`reset_round`), the expiry or eviction of its offer, or
    `vsr_transition_stop`. Releasing an offer reference that is not held
    fails the replica.
14. The primary of a view selects only from votes of one voting round: each
    echoes the nonce drawn when the round started and comes from the run
    (incarnation) whose START_VIEW_CHANGE it held by then. Every
    START_VIEW_CHANGE it holds is older than the round's nonce. So at the
    moment the nonce was drawn, `q` members were in the view together
    (docs/protocol.md "Messages from before a crash",
    decisions/votes-confirmed-in-rounds).
15. A replica that waits for its disk (`vsr_protocol_aside`) stands aside:
    it sends no START_VIEW_CHANGE, DO_VIEW_CHANGE or START_VIEW, selects
    nothing, and no election timer acts or is reported; one that expired
    acts once the wait ends
    ([decisions/stuck-disk-stands-aside](../decisions/stuck-disk-stands-aside.md)).

## How it works

### State

`struct vsr_transition` lives in the extension arena, sized by
`vsr_transition_size` from `limits.transfers`, each array aligned to
`cache_line_bytes` (64 when zero, never below `max_align_t`). Every
per-member array and every descriptor it keeps is inline, sized by
`VSR_MAX_MEMBERS` and `VSR_MAX_SPANS`. It holds:

- `peers[VSR_MAX_MEMBERS]`: per-member round state (START_VIEW_CHANGE
  received and the run that sent it, DO_VIEW_CHANGE counted, recovery
  response received and its number, what was sent, a pending recovery reply and
  its nonce). One more pending reply and nonce are kept for a learner.
- `offers[transfers]`: retained offers, each embedding a
  `struct vsr_shape_epoch` and a `struct vsr_shape_checkpoint` (`src/shapes.h`):
  its own copies of the epoch, both memberships, the checkpoint, its epoch
  and manifest spans. Copying aims every pointer into the offer, never at
  the source.
- `servers[transfers]`: fetch-server slots.
- `target`: the one selected transfer, with its phase.
- `best`: the best offer seen in the current round, with its lease and,
  when it is a local offer, its slot.
- `round`: what the replica is doing, one of `ROUND_NONE`, `ROUND_VIEW`,
  `ROUND_RECOVERY`, `ROUND_CATCHUP`, `ROUND_WARM`, `ROUND_SETTLE`, `ROUND_EPOCH`.
- the committed floor, the highest view that this run's recoveries in the
  epoch were told of, the recovery and discovery nonces, the replica's own view-change nonce and the last one
  its view's primary sent, the discovery peer and the warm-up and epoch donor
  cursors, timers (`retry_at`, `election_at`, `warm_at`), whether the round
  waits before it asks anybody (`pausing`), the boot-restore
  state, the sequence of the old-epoch fence's STORE and the flags
  `quorum_recovery`,
  `uninitialized_hint`, `warmed`, `rebuilt` (an earlier round of the transfer
  under way has installed its checkpoint) and `redirect_pending`.

`reset_round` ends a round. It cancels an adopted snapshot, clears the best
offer and the target, drops the local offer reference, the voting round and
all peer flags (pending recovery replies among them), drops pending START_VIEW and
PREPARE_OK sends, the sent DO_VIEW_CHANGE, the outstanding discovery and
the warm-up timer, and raises the committed floor to `desired_commit` and
`status.committed`. It leaves the round kind and its timers to its caller.

### Driving

`vsr_transition_poll` does at most one step per call and returns whether it
did one. It does nothing until the module is enabled: by replication
first being ready, a round, a boot hook, a served fetch or a redirect. It
stays enabled until `vsr_transition_stop`. In order:

1. Once the host's TIME is known, arms every deadline set before it: a
   round's retry, a whole `retry_ns` ahead when the round pauses, a catch-up's
   election or that of a view round's transfer, a target's fetch retry, an
   offer's expiry. A view round without a target arms its own election timer.
2. Sends a pending NEW_EPOCH redirect.
3. Releases one idle expired offer.
4. Runs boot restore, then the target's current phase.
5. Starts the next view when the election timer expires during a catch-up,
   a view-change transfer, or a view round that has selected nothing and
   whose hard state is safe, or when a NORMAL backup's replication election
   timer (`election_at` in the replication state) expires; never aside
   (invariant 15).
6. Runs the view round, warm-up's timer, the recovery round or a learner's
   round that settles one, discovery, the
   START_VIEW and acknowledgment sends, recovery replies and the fetch
   server, the first that does something. The view round and START_VIEW
   do nothing aside.

`vsr_transition_event` sees every MESSAGE after the epoch module (the
extension consumes one received while STARTING first). In order:
it consumes a wrong-cluster message; consumes another epoch's message,
noting a redirect for an older one; passes CHECKPOINT on to the checkpoint
module whatever the view; serves GET_STATE and GET_LOG; matches NEW_STATE,
LOG and STATE_UNAVAILABLE to the target, else to discovery; notes a RECOVERY
from a non-member, a learner; consumes any other
message from a non-member or from itself; then takes RECOVERY and
RECOVERY_RESPONSE, drops PREPARE, COMMIT, START_VIEW or READ_PROBE from
anyone but the view's primary, drops a lower view, and takes the view-change
messages and PREPARE or COMMIT gaps. Any other message of a higher view is
consumed; the rest go on to replication. A fetch is answered whatever its
sender's membership; RECOVERY is taken whatever its view. PREPARE and
COMMIT are consumed and dropped during a recovery round or a transfer,
while WARMING, and while the epoch is TRANSFERRING.

`vsr_transition_complete` takes the completions the extension routes here
(tags below `VSR_TAG_CHECKPOINT_FIRST`; the module's own start at
`VSR_TAG_TRANSITION_FIRST`): offer sends, server loads, and the target's
local, comparison and anchor loads. The slot index of an offer send or a
server load rides in the tag's upper 32 bits; a target load must match the
operation ID it recorded. Control sends' completions are ignored.

`vsr_transition_deadline` gives none while the module is not enabled.
Otherwise it gives the earliest timer that the poll would act on if it
expired now
([decisions/deadline-means-work](../decisions/deadline-means-work.md)):

| Timer | Counts while |
| --- | --- |
| the round's `retry_at`, view round | no target is active, the hard state is safe, and it isn't aside |
| the round's `retry_at`, recovery round | no target is active and the hard state is safe |
| the round's `retry_at` and `warm_at`, a learner's round that settles | no target is active, the replica is WARMING and the hard state is safe |
| the round's `retry_at`, discovery | no target is active, a request is out or the round pauses, the hard state is safe or `uninitialized_hint` is set, and a SEND could be issued |
| the module's `election_at`, view round without a target | the hard state is safe and it isn't aside; it is armed only once the round holds `q` calls, its own among them |
| the module's `election_at`, catch-up round, or a primary or backup target | it isn't aside |
| replication's `election_at` | the replica is NORMAL, a member and not the primary, with no target, and isn't aside |
| the target's `retry_at` | a chunk request is out and a SEND could be issued |
| the target's `room_at` | the next entries don't fit, nothing is left to replay or capture, and the target isn't a primary's |
| `warm_at` | the replica is WARMING with its hard state safe, and no round, target or boot restore is active |
| an offer's expiry | nothing references the offer |
| a server slot's `retry_at` | the slot waits to load, and a LOAD of at least one command could be issued |

A timer that expires while its row does not hold stays expired, and the
poll acts on it in the first step where the row holds. What makes a row
hold is always an event: a completion, a message or a TIME.

### The view-change round

`enter_view` starts a round for a view at or above the current one and
below `UINT64_MAX`, if the replica is a member of the current group;
otherwise it does nothing. It ends the previous round, sets
`VSR_STATE_VIEW_CHANGE`, the view and its primary, marks the hard state
dirty, and arms the retry timer now. The election timer stays unarmed until
the round is called (below). `next_view` enters
the view after the current one, and fails the replica with
`VSR_FAILURE_EXHAUSTED` at the end of the view space.

`view_poll` runs the round while no target is selected, the hard state is
safe and the replica isn't aside:

1. **Start view change.** It counts its own START_VIEW_CHANGE and sends one
   to each other member, one per poll, with the nonce it drew on entering
   the view or, at the primary, for the last voting round. The retry timer
   resends them and the DO_VIEW_CHANGE. The first time it holds
   START_VIEW_CHANGE from `q = count - faults` members, itself among them, it
   arms the election timer `view_timeout_ns` ahead, once per round
   ([decisions/view-called-by-quorum](../decisions/view-called-by-quorum.md)).
2. **Voting round.** The primary of the view starts one when it holds
   START_VIEW_CHANGE from `q` members, itself among them, and
   again whenever it then records one from a further member or from another
   run. It forgets the votes counted and the best offer, draws a new nonce,
   and sends START_VIEW_CHANGE again with it. This comes before step 1's
   sends, so no call leaves with a nonce already replaced.
3. **Do view change.** With `q` START_VIEW_CHANGE senders, itself among them,
   a replica takes a local offer (`offer_current`; it waits if none can be
   made). A backup that also holds the primary's sends it to the view's
   primary as DO_VIEW_CHANGE, echoing the primary's nonce, and again when that
   nonce changes. The primary counts its own as one of the round's votes.
4. **Offer selection.** `consider_offer` keeps the best offer and raises
   the committed floor. With `q` votes in the round the primary selects
   the best with goal `TARGET_PRIMARY`.
5. **Start view.** The selected history is installed (see
   [transfer.md](transfer.md) "State transfer"). On reaching NORMAL the
   primary sends START_VIEW to each other member, with its current offer
   (`offer_current`), once replication is ready.

When the election timer expires before the round selects, or during its
transfer, the replica moves to the next view. A round that no quorum has
called for has no election timer: it stays in its view, repeating its call
every `retry_ns`, which stores nothing. Its own call counts only once its hard
state is safe, so a replica that can't store never counts itself. A member that
hears nobody therefore goes at most one view past the last view a quorum
called for, by a NORMAL backup's or a catch-up's timer, and stores that view
once. The timer starts at the q-th call, not on entering the view, so a quorum
that forms late gets a whole `view_timeout_ns` to finish the view change it
called. A backup's transfer renews
the timer while it makes progress (see [transfer.md](transfer.md) "State
transfer"); the new primary's does not, since the group has no primary
until it ends.

A replica that waits for its disk stands aside (invariant 15). It still
records the calls it receives and follows a higher view in memory, which
raises no view by itself. As primary it falls silent
([replication.md](replication.md) "Standing aside").

Receiving:

- START_VIEW_CHANGE is ignored while RECOVERING, WARMING or while the epoch
  is TRANSFERRING. Only one of a higher view enters that view. One of the
  replica's own view leaves a catch-up alone: that view has a primary already,
  and if it is gone the catch-up's election timer runs out. While the view
  round has no target, the sender is
  counted with the incarnation of its nonce, which replaces an earlier run's,
  and a backup keeps the nonce of the view's primary.
- DO_VIEW_CHANGE never moves the replica. It is dropped unless the replica
  is the primary of its current view, in a view round with no target; the
  message is of that view; its offer is compatible (the same current and
  previous memberships and boundary as the local epoch) and in that view; and
  it belongs to the voting round: it echoes the round's nonce, and its
  offer's revision is of the run whose START_VIEW_CHANGE is held. Then the
  sender is counted and the offer considered.
- START_VIEW is ignored during a recovery round or a TRANSFERRING epoch,
  and needs a compatible offer whose view and last normal view are the
  message's. A ready replica in that view whose stable log end and
  commitment already reach the offer's only owes the primary a PREPARE_OK.
  One of the replica's own view whose log lacks the entry at the committed
  floor is never selected: the view has committed more since it was made, and
  a later COMMIT overtook it. A NORMAL replica owes a PREPARE_OK for it; any
  other drops it and keeps its catch-up. The replica doesn't check that the
  floor is of this view: a view's log starts with every entry committed before
  it, and a log that broke this would be dropped too, not latched as a failure.
  Otherwise the backup enters the view if needed and selects the offer with
  goal `TARGET_BACKUP`, unless a transfer is already running in that view.
- After the transfer the backup sends PREPARE_OK for `stable_end - 1`
  (`ack_pending`).

### Epoch hooks

The epoch module drives the handoff (see [epochs.md](epochs.md)). It calls:

- `vsr_transition_epoch_fence`: before entering a learned epoch whose
  boundary is past local commitment, persist the old epoch as a RECOVERING
  hard state once no store, application or result is in flight. It sets
  the state RECOVERING on its first call, before that store, and returns
  true once the store is safe. The record holds the old epoch, in the last
  phase that was recorded for it, and `stable_commit` as commitment. One of a
  removed donor whose RETIRED record isn't taken up yet stays RETIRED. A hinted
  replica with
  nothing stored needs no fence; that call clears the hint.
- `vsr_transition_epoch_entered`: entering an epoch ends the round
  (invariant 12), clears the round's timers and highest view, and consumes
  the fence. The epoch module calls it before installing the new
  configuration.
- `vsr_transition_epoch_recover`: a replica owing a quorum recovery that is
  a member of the learned epoch, with `f > 0` there, restarts recovery in
  that epoch, with the boundary as committed floor and replay off. It drops a
  boot restore still under way: a durable restart can find the epoch recorded,
  or its boundary in the log it replays, and the restore would then enter the
  recorded state. It returns false otherwise, and the single-donor transfer
  applies; that transfer doesn't clear the debt.
- `vsr_transition_epoch(peer, boundary)`: start an epoch discovery at
  `peer`, state TRANSITIONING, replay off, no election timer. The floor is the
  boundary or, if higher, what the replica itself knows to be committed. It
  marks the hard state dirty and resets the fence.
  Here and in `vsr_transition_epoch_recover`, a replica that has stored
  nothing yet also marks its identity for writing.
- `vsr_transition_busy`: a target, a boot restore or a round is running.
  The epoch module installs only when it is false; the checkpoint module
  defers a witness's publication of an advertised anchor while it is true.
- `vsr_transition_installing`: the same without the rounds. It defers that
  publication on a witness short of room, whose rounds might not end before its
  log is compacted.
- `vsr_transition_capture_allowed`: whether a full replica short of room may
  capture now: in a transfer between two chunks, when the next doesn't fit and
  what it has proven is replayed, and once a transfer's or a start's last replay
  is over. Inside a handoff, whose replay ends at the boundary, the capture also
  waits for every entry that can be applied before the epoch is STEADY.
- `vsr_transition_storing` and `vsr_transition_starves`: whether a transfer
  compares or stores a chunk, and whether it stands still for lack of room.
  Replication moves no tail during the first, and the second lets the first move
  after a start begin (decisions/uncommitted-tail-moves).
- `vsr_transition_hard`: adjusts a hard state built here or by the
  checkpoint module. A RECOVERING record stays RECOVERING while the replica
  recovers; otherwise a TRANSFERRING epoch whose boundary is past the
  record's commitment is recorded TRANSITIONING.
- `vsr_transition_recovery_owed`: `quorum_recovery`, which
  `vsr_protocol_hard` records in every hard state.
- `vsr_transition_issued`: adds to a hard state what this module's NORMAL record
  says, from its STORE until the replica enters NORMAL (`TARGET_NORMAL`): the
  state, and no owed recovery if the record ends one. A new round ends it, and
  so does, for the state, a later epoch's descriptor that waits for the fence
  (decisions/hard-state-continues-the-last).

A transfer for an epoch, or a recovery inside a TRANSFERRING epoch, ends at
replay with the state TRANSITIONING and no round; the epoch module then
installs. An epoch transfer whose donor is given up can end the same way with the
replica's own history ([transfer.md](transfer.md) "Restarting selection").

When the replica's epoch has a previous group, a message from an older
epoch that is a fetch, or comes from a member of either group, sets a
redirect: once the boundary is committed and the hard state safe, the
replica sends that peer NEW_EPOCH with its epoch, numbered with the
boundary, once. The epoch module asks for the same answer to a START_EPOCH of an
older epoch, whoever sent it (`vsr_transition_redirect`). One redirect is
pending at a time; a later one replaces it, and the peer asks again.

### Stored and wire forms

Each row is one `vsr_protocol_store` transaction this module issues. Every
other hard state on these paths (a view fence, a catch-up's VIEW_CHANGE,
RECOVERING when recovery starts, TRANSITIONING, the commitment that a transfer
without room raises) is written by replication
from `hard_dirty`, unless the last record issued says the same
(decisions/unchanged-hard-state-not-stored).

| Issued by | Changes | Hard state |
| --- | --- | --- |
| `append_chunk` | TRUNCATE at the first differing op, when it replaces entries; APPEND, unless there is room for none | commitment held in `[stable_commit, last op]`, through `vsr_transition_hard` |
| `fetch_phase`, at the selected end | TRUNCATE at the selected log end | the selected commitment raised to the floor, through `vsr_transition_hard` |
| `replay_phase` | none | NORMAL, `last_normal_view = view`, commitment `stable_commit`; `recovery_owed` 0 after a quorum recovery |
| `vsr_transition_epoch_fence` | none | RECOVERING in the old epoch, or RETIRED if the last record said so, commitment `stable_commit` |

Each message's header carries the cluster, the replica's epoch, view and
ID. Message bodies are those of docs/vsr-api.md.

| Message | Number | Body |
| --- | --- | --- |
| START_VIEW_CHANGE | 0 | the sender's nonce |
| DO_VIEW_CHANGE | the offer's `log_end - 1` | the primary's nonce; the offer |
| START_VIEW | the offer's `log_end - 1` | the offer |
| PREPARE_OK after a transfer | `stable_end - 1` | none |
| RECOVERY | 0 | the round's nonce, no state |
| RECOVERY_RESPONSE | primary: the offer's `log_end - 1`; others: `stable_end - 1` | the request's nonce; the offer from the primary only |
| discovery GET_STATE | 0 | revision zero, `first = end = 0`, one entry, `command_bytes + manifest_bytes` bytes, a fresh nonce |
| GET_LOG, range GET_STATE | 0 | the selected revision, `[next, log_end)`, `fetch_budget`'s limits, a fresh nonce |
| NEW_STATE, LOG, STATE_UNAVAILABLE | the offer's `log_end - 1` | a chunk (see [transfer.md](transfer.md) "Offers and the fetch server") |
| NEW_EPOCH | the boundary | the replica's epoch |

## Edges

- **Extension** (`src/extension.c`, [overview.md](overview.md)): calls
  `vsr_transition_event` after the epoch module and before checkpoints and
  reads; polls it after the epoch module; routes completions by tag range;
  takes the minimum of its deadline and min-sequence with the others';
  stops it after the epoch module; calls its boot hooks, telling the epoch
  module of a loaded store afterwards; allows application only when
  `vsr_transition_apply_allowed`.
- **Replication** (`src/protocol.c`, [replication.md](replication.md)):
  this module reads and writes the replication state (`log_end`,
  `written_end`, `stable_*`, `desired_commit`, the hard-state flags,
  `replay`, routes, its election timer), and calls `vsr_protocol_store`,
  `vsr_protocol_emit`, `vsr_protocol_log_*`, `vsr_protocol_load_log`,
  `vsr_protocol_hard`, `vsr_protocol_configuration`,
  `vsr_protocol_history_changed`, `vsr_protocol_nonce`,
  `vsr_protocol_ready`, `vsr_protocol_cut`, `vsr_protocol_available_bytes`
  and `vsr_protocol_normal`. Replication persists a dirty hard state, applies
  committed entries (before it is ready only while `replay` is on, and
  only while application is allowed), and receives only the messages this
  module leaves unconsumed.
- **Checkpoints** (`src/checkpoint.c`, [checkpoint.md](checkpoint.md)):
  `vsr_checkpoint_published` for offers and local anchors;
  `vsr_checkpoint_pin`/`unpin` for offer images; `vsr_checkpoint_adopt`,
  `cancel_adoption`, `busy` and `adoption_status` in the snapshot phase and
  boot restore; `vsr_checkpoint_rebuilds` before a transfer goes back to the
  replica's own checkpoint; `vsr_checkpoint_recover` at boot;
  `vsr_checkpoint_revision_ready` before an offer. The checkpoint module
  calls `vsr_transition_hard`, consults `vsr_transition_busy` or
  `vsr_transition_installing` before a witness publishes an advertised anchor,
  and `vsr_transition_capture_allowed` before a capture for lack of room, which
  this module waits for with `vsr_checkpoint_relief`.
- **Epochs** (`src/epochs.c`, [epochs.md](epochs.md)): the hooks above, and
  `vsr_epochs_apply_allowed` for an entry that stops a replay without room,
  `vsr_epochs_waiting` before a NORMAL record, `vsr_epochs_settling` before an
  adoption, and `vsr_epochs_discovered` when a discovery starts a member's quorum
  recovery.
  The epoch module handles a later epoch's messages before this one sees
  them.

## Failure handling

- **Invariant failures** (`VSR_FAILURE_INVARIANT`): a selected log not
  past the committed floor; a chunk or comparison load differing at or
  below `stable_commit`; an append outside `(stable_commit, written_end]`;
  a fetch cursor past the selected end or a written end that misses it; a
  log past op 1 without a checkpoint when making an offer; an unbalanced
  offer reference; a refused recovered checkpoint at boot.
- **Storage failures** (`VSR_FAILURE_STORAGE`): a load completing with an
  error other than RETRY (and, for the anchor load, NOT_FOUND); a local
  target load returning no entries or entries past the selected end; a
  comparison load returning no entries or more than the chunk has left to
  compare.
- **View exhaustion** (`VSR_FAILURE_EXHAUSTED`): no view left after the
  current one.
- **RETRY** completions clear the load and are reissued by the next poll;
  a server load retries on its timer.
- **Lease retain failures** have already failed the engine; the code
  leaves state as it was.
- **Lost messages** are covered by retry timers on every request
  (START_VIEW_CHANGE, DO_VIEW_CHANGE, RECOVERY, discovery, fetch) and by
  the election timer on catch-up rounds and on view-change rounds that a
  quorum has called for. START_VIEW, the
  PREPARE_OK after a transfer, a RECOVERY_RESPONSE and a NEW_EPOCH
  redirect are sent once.
- **Mismatched replies**: a chunk or discovery reply that does not answer
  the outstanding request is consumed and dropped; the retry timer asks
  again.
- **Refused sends and stores**: a send or store the output cannot take
  leaves the step undone, and the next poll tries it again. A retry whose
  send is refused neither moves a discovery to its next peer nor counts as
  an unanswered fetch.
- **Stale offers**: STATE_UNAVAILABLE, an adoption failure, entries that don't
  fit, or an exhausted epoch or warm-up donor restart selection rather than
  substituting another history. An epoch transfer ends instead if the replica's
  own history is enough.
- `vsr_transition_stop` ends the round and releases every server slot and
  offer.

## Tests that prove it

- `tests/integration/view_change_edges.c`: a recovering would-be primary,
  clock skew and interrupted views, timers before the first TIME,
  unavailable and expired offers, lowest-source ties, view exhaustion,
  a tiny log cache, a replaced uncommitted suffix, a selected local log,
  ignored messages, duplicate START_VIEW, restart while recovering, learner
  donor rotation; which votes count and when a voting round starts again
  (`votes_in_rounds`, invariant 14), and that a DO_VIEW_CHANGE never moves
  the replica (`vote_moves_nobody`). Deadlines: none passed while a selected
  log's LOAD is held (`held_load_deadline`), a silent primary replaced exactly at the
  backup's election timer (`silent_primary`), and a retry whose SEND is
  refused neither moving to another donor nor counting as unanswered
  (`refused_retry_keeps_donor`).
- `tests/integration/transitions.c`: a catch-up keeps the vote
  (`intact_gap_keeps_vote`), an interrupted transfer keeps its suffix,
  the recovered reconfiguration fence, batched transfer. For a catch-up and
  for a backup's transfer after START_VIEW: several view timeouts of slow
  chunks, or of one held STORE, FETCH, INSTALL or APPLY, keep the view
  (`slow_transfer`), a selected offer renews the timer (`late_offer`), and a
  primary that sends heartbeats but serves no fetch is replaced
  (`silent_source`). A dead source ends a catch-up (`dead_source`), once a
  chunk's STORE held past the view timeout completes (invariant 15), and a new
  primary's own transfer stays bounded (`bounded_primary_transfer`).
- `tests/integration/offers.c`: the fetch server's discovery and ranges,
  renewal, expiry, eviction, saturation, offers before TIME, stop while
  serving, and a server slot's retry that waits for a free operation slot
  without being reported (`retry_without_slot`).
- `tests/integration/lifecycle.c`: stop and failure matrices, completion
  validation, crashes during append and snapshot, a late fetch after the
  source's offer timed out.
- `tests/integration/full_log.c`: a start, a recovery and a transfer with a full
  log: the checkpoint before NORMAL, also after five failed CAPTUREs
  (`start`, `recovery`), and between two chunks (`transfer`,
  `transfer_by_steps`), also of entries that only the source knew to be
  committed (`partial_recovery`, `unheard_of`), without a second INSTALL in the
  next round (`renewed`), and as far as a handoff lets them be applied
  (`blocked`); an epoch transfer ends there with what it holds. A recovery keeps
  its own checkpoint and results (`kept`, `with_epoch`), in a handoff too
  (`in_handoff`). It takes the group's when a CHECK_EPOCH holds it up without room
  (`blocked_recovery`, `blocked`), or when its log ends before that one or holds
  another entry there (`partial_recovery`, `diverged`). An entry that must be replaced without room goes by a TRUNCATE
  alone, also across a crash before or after that STORE, and with room by one
  STORE (`replaced`); the tail that stays moves at once, and once more as a whole
  after a crash that cuts its move short (`replaced_after_tail`). A start moves
  no tail while no transfer lacks room (`start_alone`).
  Every TRUNCATE of these tests is checked against invariants 3 and 4
  (`observe_cut`).
- `tests/integration/transfer_audit.c`: an offer made after a trim
  completes.
- `tests/integration/epochs.c`: handoff through these hooks.
- Regressions: `anchor_behind_applied` (the snapshot phase's applied
  exception), `compare_load_order` (one comparison load),
  `witness_prefix`, `transfer_anchor` and `recovery_coverage` (witness
  anchors), `recovery_into_handoff`, `epoch_announcement_recovery` and
  `review_epoch_recovery_vote` (invariant 9 across epochs),
  `recovery_before_boundary` (invariant 9: no recovery completes under an
  undecided boundary, whether it then commits or is discarded, in a steady
  epoch or inside a handoff, across a durable restart, and for a member that
  the next group leaves out; nor does a witness's under a committed one that it
  hasn't been notified of; and a discarded boundary that the group has trimmed
  holds nobody back),
  `admitted_recovery` (invariant 9: a replica that a RECONFIGURE admitted and
  that lost its state recovers from a quorum in the first group that names it
  and has `f > 0`; the debt is stored, survives further restarts and epochs, and
  is cleared once paid; learners that owe nothing need one donor),
  `learner_settles` (invariants 8 and 9: a learner settles its debt with `q` answers
  from one view, the primary's among them, and a history without a RECONFIGURE, and
  with nothing less; it follows the group meanwhile, stores only the record that ends
  the debt, owes until that is durable, and shares the members' one slot),
  `seeded_recovery` (invariant 9: a member without a store whose seed names it),
  `witness_recovery` (invariant 9: a witness that lost its state waits for
  `f + 1` full members to hold the prefix, whatever role it restarts with, and no
  longer; a full member keeps a prefix that closes with the checkpoint's entry
  though its image is lost, and no other),
  `learner_follows` and `learner_restart` (warming),
  `boundary_from_view_change` (invariant 12),
  `donor_changes_view` (an epoch transfer from a donor in VIEW_CHANGE, its
  view until and after it ends, a crash at each step of it, and a first donor
  that dies at each step; what a catch-up, a warm-up and a recovery refuse),
  `late_vote` (invariant 14:
  votes of runs that lost their state, with three and five members, and
  elections after every member has restarted),
  `view_change_minimum` (transfer under the minimum budget),
  `held_store_deadline` (each kind of round with its hard-state STORE held),
  `restart_without_refill` (the wait after a failed selection in each kind of
  round, and that failing rounds and repeated starts store next to nothing),
  `called_view` (a backup or a primary cut off for 5,000 view timeouts goes at
  most one view on and stores a bounded number of records, and its return
  changes the others' view at most once; a round moves on `view_timeout_ns`
  after its q-th call, not at once; a witness and a full member move past a dead
  primary's view; a group of one),
  `recovery_below_view` (invariant 9: a member that called a view alone and
  crashed recovers in its group's lower view, with three members and five; it
  keeps the stored view while fewer than `q` answer, across another crash too;
  an answer from below its last normal view doesn't count, and answers from two
  views don't add up),
  `called_catchup` (a call for the view a member is catching up in leaves the
  catch-up alone, and the primary's answer still makes the member NORMAL; a call
  for a higher view ends it; with the primary dead, the catch-up's election timer
  starts the next view however often its own is called for),
  `commit_before_start_view` (a START_VIEW that a COMMIT of its view overtook
  fails nobody: a catch-up goes on and completes, a NORMAL member acknowledges
  what it holds; one whose log ends with the entry at the floor is taken; and
  invariant 2: a later view's log that lacks that entry fails the replica),
  `hard_state_continues` (a hard state built while the NORMAL record isn't taken
  up says NORMAL, and no owed recovery if that record ended one; a later view or a
  waiting descriptor ends it; a transfer's RESTORE doesn't undo the role that
  STEADY settles),
  `stuck_disk` (invariant 15: a stuck primary is replaced, stuck backups
  elect no one until their STOREs complete, and no stuck member calls or
  votes),
  `check_epoch_in_handoff` (invariant 10: a transfer and a restart inside a
  handoff end at the boundary, as a replay of the rest, and in a steady epoch
  only once everything is applied and its results are stored).
- `tests/fuzzy/cluster.c` runs whole clusters under seeded random
  schedules and faults; most regressions above came from its seeds.

## Known limits

None in the view change itself. [recovery.md](recovery.md) and
[transfer.md](transfer.md) list those of their paths.
