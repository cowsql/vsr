# View change, recovery and state transfer

Covers: `src/transition.c`, `src/transition.h`
Contract: `include/vsr.h`; docs/protocol.md "Authority and quorums", "Preparation and view change", "Restart and persistence", "Epoch handoff and witnesses", "Checkpoints and immutable offers"; docs/vsr-api.md "Log and checkpoint transfer"
Tests: `tests/integration/view_change_edges.c`, `tests/integration/transitions.c`, `tests/integration/offers.c`, `tests/integration/lifecycle.c`, `tests/integration/transfer_audit.c`, `tests/integration/epochs.c`, `tests/regression/anchor_behind_applied.c`, `tests/regression/compare_load_order.c`, `tests/regression/witness_prefix.c`, `tests/regression/transfer_anchor.c`, `tests/regression/recovery_coverage.c`, `tests/regression/recovery_into_handoff.c`, `tests/regression/epoch_announcement_recovery.c`, `tests/regression/review_epoch_recovery_vote.c`, `tests/regression/learner_follows.c`, `tests/regression/learner_restart.c`, `tests/regression/boundary_from_view_change.c`, `tests/regression/view_change_minimum.c`, `tests/fuzzy/cluster.c`

## Purpose

The transition module moves a replica between histories. It runs every
path that ends with the replica holding a log it did not build itself by
following PREPAREs:

- the view change, which picks the history of a new view;
- quorum recovery, after state loss or a replicated-mode restart;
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
transfer" gives the message forms; [DESIGN.md](../../../DESIGN.md)
"Replication and recovery" gives the durability policies. This doc says how
the code keeps those promises.

## Invariants

1. A replica sends START_VIEW_CHANGE or DO_VIEW_CHANGE, counts its own
   vote, or sends a recovery or discovery request only while its hard state
   is safe (`hard_safe`: stored, not dirty, and `safe_sequence` past it).
   The one exception is the discovery of a replica with no store whose seed
   names a later epoch (`uninitialized_hint`), which has nothing to fence.
   Entering a view or a recovery marks the hard state dirty, so the new
   view fence or RECOVERING record is safe before the first vote.
2. Selection ranks offers by `last_normal_view`, then `log_end`, then the
   lower source ID, and tracks a committed floor: the greatest committed
   position seen in any offer, gap message, epoch boundary or local state.
   A selected log whose end does not pass the floor fails the replica with
   `VSR_FAILURE_INVARIANT` (`select_best`).
3. A committed entry is never truncated or replaced. Drain truncates no
   stored entry; a chunk entry that differs from a local entry at or below
   `stable_commit` fails the replica; an append whose first entry is at or
   below `stable_commit` fails it too.
4. A local suffix is truncated only from its first entry proven different
   from the selected history, or past the selected log end. Each truncation
   goes in one store transaction with the hard state, and with the new
   entries when it replaces some.
5. A fetched chunk is taken only if it answers the outstanding fetch: same
   source, nonce and `first`; exactly the selected offer's metadata
   (`same_offer`); `first < next <= end`; consecutive ops; and within the
   request's entry and byte limits.
6. An offer slot is immutable while used: its revision, metadata, epoch and
   checkpoint are copies taken once. Its revision is kept from RECLAIM
   (`vsr_transition_min_sequence`), and on a full member its checkpoint
   image stays pinned, until the slot is released. Short of
   `vsr_transition_stop`, a slot with references is never released or
   reused.
7. An offer is made only from a settled local state: the epoch boundary
   committed, the hard state safe, the checkpoint revision reconciled, and
   `stable_end == written_end == log_end`.
8. Only a ready NORMAL member answers RECOVERY, and only the primary's
   response carries an offer. A RECOVERING replica answers no discovery.
9. Recovery selects only when `q` other members of the current membership
   have answered in one view, the primary of that view among them, and the
   best offer is that primary's. The replica stays owed a quorum recovery
   (`quorum_recovery`) until such a recovery completes.
10. A replica becomes NORMAL after a transfer only once the selected log is
    stable to its end, the committed floor is stable, a full member has
    applied and stored client results through `applied_needed`, and a
    NORMAL hard state with `last_normal_view = view` is safe.
11. Application is fenced during a transfer until its replay phase, and
    during boot restore until the snapshot install has started and the
    checkpoint module is idle (`vsr_transition_apply_allowed`).
12. Entering an epoch ends every round of the old one: votes, the best
    and local offers, the target, and pending START_VIEW and PREPARE_OK
    sends are dropped; the committed floor carries over.
13. Each lease, offer reference and checkpoint pin taken here is released
    once, by whichever ends its use: the completion of the operation that
    carries it, the end of the phase or round that holds it
    (`reset_round`), the expiry or eviction of its offer, or
    `vsr_transition_stop`. Releasing an offer reference that is not held
    fails the replica.

## How it works

### State

`struct vsr_transition` lives in the extension arena, sized by
`vsr_transition_size` from `limits.members`, `limits.transfers` and
`limits.spans_per_blob`. It holds:

- `peers[members]`: per-member round flags (START_VIEW_CHANGE and
  DO_VIEW_CHANGE received, recovery response received, what was sent, a
  pending recovery reply and its nonce).
- `offers[transfers]`: retained offers, each with its own copies of the
  epoch, both memberships, the checkpoint, its epoch and manifest spans.
- `servers[transfers]`: fetch-server slots.
- `target`: the one selected transfer, with its phase.
- `best`: the best offer seen in the current round, with its lease and,
  when it is a local offer, its slot.
- `round`: what the replica is doing, one of `ROUND_NONE`, `ROUND_VIEW`,
  `ROUND_RECOVERY`, `ROUND_CATCHUP`, `ROUND_WARM`, `ROUND_EPOCH`.
- the committed floor, timers (`retry_at`, `election_at`, `warm_at`), the
  boot-restore state, the old-epoch fence and the flags `quorum_recovery`,
  `uninitialized_hint`, `warmed` and `redirect_pending`.

`reset_round` ends a round. It cancels an adopted snapshot, clears the best
offer and the target, drops the local offer reference and all peer flags,
and raises the committed floor to `desired_commit` and `status.committed`.

### Driving

`vsr_transition_poll` does at most one step per call and returns whether it
did one. It does nothing until the module is enabled: by replication
first being ready, a round, a boot hook, a served fetch or a redirect. In
order:

1. Arms untimed deadlines once the host's first TIME is known.
2. Sends a pending NEW_EPOCH redirect (see "Epoch hooks").
3. Releases one idle expired offer.
4. Runs boot restore, then the target's current phase.
5. Starts the next view when the election timer expires during a catch-up
   or a view-change transfer, or when a NORMAL backup's replication
   election timer (`election_at` in the replication state) expires.
6. Runs the view round, the recovery round, discovery, warm-up, the
   START_VIEW and acknowledgment sends, recovery replies and the fetch
   server, the first that does something.

`vsr_transition_event` sees every MESSAGE after the epoch module. In order:
it consumes a wrong-cluster message; consumes another epoch's message,
noting a redirect for an older one; passes CHECKPOINT on to the checkpoint
module whatever the view; serves GET_STATE and GET_LOG; matches NEW_STATE,
LOG and STATE_UNAVAILABLE to the target, else to discovery; consumes a
message from a non-member or from itself; then takes RECOVERY and
RECOVERY_RESPONSE, drops PREPARE, COMMIT, START_VIEW or READ_PROBE from
anyone but the view's primary, drops a lower view, and takes the view-change
messages and PREPARE or COMMIT gaps. Any other message of a higher view is
consumed; the rest go on to replication.

`vsr_transition_complete` takes the completions the extension routes here
(tags below `VSR_TAG_CHECKPOINT_FIRST`; the module's own start at
`VSR_TAG_TRANSITION_FIRST`): offer sends, server loads, and the target's
local, comparison and anchor loads. `vsr_transition_deadline` gives the
earliest round, election, target, warm-up, offer and server deadline, and
none while the module is not enabled.

### The view-change round

`enter_view` starts a round for a view at or above the current one, if the
replica is a member of the current group. It sets `VSR_STATE_VIEW_CHANGE`,
the view and its primary, marks the hard state dirty, and arms the retry
timer now and the election timer at `view_timeout_ns`. `next_view` enters
the view after the current one, and fails the replica with
`VSR_FAILURE_EXHAUSTED` at the end of the view space.

`view_poll` runs the round while no target is selected and the hard state
is safe:

1. **Start view change.** It counts its own START_VIEW_CHANGE and sends one
   to each other member, one per poll. The retry timer resends them and
   the DO_VIEW_CHANGE.
2. **Do view change.** With `q = count - faults` START_VIEW_CHANGE senders,
   it takes a local offer (`offer_current`; it waits if none can be made).
   A backup sends it to the view's primary as DO_VIEW_CHANGE. The primary
   counts its own as one of the offers.
3. **Offer selection.** `consider_offer` keeps the best offer and raises
   the committed floor. With `q` DO_VIEW_CHANGE offers the primary selects
   the best with goal `TARGET_PRIMARY`.
4. **Start view.** The selected history is installed (see "State
   transfer"). On reaching NORMAL the primary sends START_VIEW to each
   other member, with its current offer (`offer_current`), once
   replication is ready.

When the election timer expires before the round selects, or during its
transfer, the replica moves to the next view.

Receiving:

- START_VIEW_CHANGE and DO_VIEW_CHANGE are ignored while RECOVERING,
  WARMING or while the epoch is TRANSFERRING. A higher view, or any view
  during a catch-up, enters that view. While the view round has no target,
  the sender is counted. A DO_VIEW_CHANGE is taken only at the view's
  primary and only with an offer compatible with the local epoch and in
  the message's view; otherwise it is dropped.
- START_VIEW is ignored during recovery or a TRANSFERRING epoch, and needs
  a compatible offer whose view and last normal view are the message's. A
  ready replica already holding that history in that view only owes the
  primary a PREPARE_OK. Otherwise the backup enters the view if needed and
  selects the offer with goal `TARGET_BACKUP`, unless a transfer is already
  running in that view.
- After the transfer the backup sends PREPARE_OK for `stable_end - 1`
  (`ack_pending`).

### Recovery

`begin_recovery` starts a round with a fresh nonce, sets
`VSR_STATE_RECOVERING`, sets `quorum_recovery`, records the current view as
the highest seen, and marks the hard state dirty. It has no election timer.

- **Requests.** `recovery_poll` sends RECOVERY to each other member, one
  per poll, and resends on the retry timer.
- **Answering.** A ready NORMAL member records the request's nonce and
  answers in `recover_response_poll`: the primary with a current offer,
  others with no state and number zero.
- **Responses.** A response counts if it echoes the nonce, is not from a
  lower view, carries state exactly when it comes from that view's primary,
  and its offer is compatible and in that view. A response from a higher
  view adopts that view and primary and restarts the recovery with a new
  nonce, so counted responses all share one view.
- **Selection.** With `q` responses from other members, the primary of the
  highest view among them and its offer the best, the replica selects with
  goal `TARGET_RECOVERY` and `rebuild` set. A replica that is itself the
  primary of that view waits until its peers move to another view.

On completion the replica clears `quorum_recovery`. If the epoch is
TRANSFERRING it hands the installation to the epoch module, as an epoch
transfer does; otherwise it becomes NORMAL and acknowledges.

### Discovery, catch-up and warming

Discovery asks one peer for its current offer: GET_STATE with revision zero,
one entry and `command_bytes + manifest_bytes` bytes. `begin_discovery`
starts it for a catch-up (`ROUND_CATCHUP`, state VIEW_CHANGE) or a warm-up
(`ROUND_WARM`, state WARMING); `vsr_transition_epoch` starts it for an
epoch (`ROUND_EPOCH`).

| Round | Started by | Peer, then on each retry | Goal | Rebuild |
| --- | --- | --- | --- | --- |
| catch-up | a PREPARE or COMMIT of a higher view, past the log end, or received outside NORMAL; a restarted backup or catch-up target | the primary, on every retry | `TARGET_CATCHUP` | no |
| warm-up | a learner's boot, `warm_poll`, a restarted warm-up target | the primary, then the current group's full members in turn | `TARGET_WARM` | until warmed once |
| epoch | the epoch module, a restarted epoch target | the given peer, then full members of both groups in turn | `TARGET_EPOCH` | yes |

- A catch-up marks the hard state dirty, persisting a VIEW_CHANGE fence:
  the replica keeps its vote, since its history is intact
  ([decisions/catchup-keeps-vote](../decisions/catchup-keeps-vote.md)).
  The gap message raises the committed floor to its commit number. A
  catch-up has an election timer
  ([open/catchup-election-timeout](../open/catchup-election-timeout.md)).
- A reply is accepted only as NEW_STATE from the asked peer, with the
  discovery nonce, no entries, `first = next = 0`, a compatible offer whose
  view and last normal view are the message's view, and a committed
  position at or above the floor. A reply from a lower view is dropped. It
  sets the view and primary and, except in a warm-up or epoch round where
  any full member may answer, needs the reply to come from that primary.
  It then selects the offer.
- **Warming.** A learner is WARMING. `warm_poll` starts a warm-up discovery
  once a heartbeat while it is idle, its hard state safe, and no boot
  restore runs. The first warm-up rebuilds: it installs a checkpoint even
  when its own is as new. Later ones (`warmed`) do not, and fetch from past
  the learner's committed prefix. A completed warm-up leaves the replica
  WARMING with no round.
- **No store, later seed.** If the seed names an epoch above zero,
  `vsr_transition_boot_missing` starts a warm-up with
  `uninitialized_hint`. Discovery then runs without a safe hard state, and
  accepts an offer whose current membership equals the seed's. It adopts
  the offered epoch as TRANSFERRING and the offered view. A replica started
  with RECOVER that is a member of that epoch then begins a quorum recovery
  there instead of transferring.

### State transfer

`select_best` turns the best offer into the target, starting at `drain`.
`target_poll` runs one phase step per poll:

| Phase | Waits for | Does | Next |
| --- | --- | --- | --- |
| drain | no store in flight, application idle, no results pending, no log load | drops proposals past `written_end` not yet issued to the store, answering their routes NOT_PRIMARY; truncates nothing stored ([decisions/transfer-keeps-suffix](../decisions/transfer-keeps-suffix.md)) | snapshot |
| snapshot | the checkpoint module | adopts a checkpoint if needed, then sets the fetch cursor | fetch |
| fetch | the previous store safe; one fetch or load at a time | requests the next chunk; at the selected log end truncates any longer local tail, then sets the target commitment and turns replay on | compare, or replay |
| compare | an outstanding comparison load | compares the chunk with the local log | append |
| append | the previous store safe | stores the chunk from its first differing entry | fetch |
| replay | hard state safe, the selected log stable, the floor stable, application and checkpoint idle, a full member's application through `applied_needed` | persists NORMAL with `last_normal_view = view`, or ends a warm-up or handoff | normal, or none |
| normal | that store safe | ends the round; marks START_VIEW (primary) or PREPARE_OK (others) pending; calls `vsr_protocol_normal` | none |

**Snapshot.** The target adopts the offer's checkpoint when it is
rebuilding, or when the checkpoint is newer than the local published one.
These exceptions apply:

- Unless rebuilding, a full member whose application has already applied
  the checkpoint's op keeps its state; INSTALL never moves the application
  behind what it has applied.
- A witness keeps its prefix when the offer has no checkpoint, when the
  checkpoint is at or below its `stable_commit`, or, unless rebuilding, when
  it holds the very entry the anchor closes with (same op, view and epoch:
  `anchor_retained`). It reads that entry from the cache or with one anchor
  LOAD; a NOT_FOUND counts as not held.
- On a full member, a newer local checkpoint at or below the selected
  committed position replaces an older or absent selected one.
- In an epoch transfer or a recovery, a replica that is a full member of
  the current group adopts as a full member, so a promoted witness rebuilds
  application state.

`vsr_checkpoint_adopt` returning AGAIN waits; an error, or a failed
adoption seen once the module is idle, restarts selection. The fetch
cursor then starts at the later of both log begins, past the published
checkpoint's op, and past `stable_commit` for a warmed learner. A cursor
beyond the selected log end fails the replica.

**Fetch.** The target asks its source for `[next, log_end)` at the selected
revision, sized by `fetch_budget`
([decisions/fetch-sized-from-free-budget](../decisions/fetch-sized-from-free-budget.md)).
A view-change target (primary or backup) sends GET_LOG; the others send
range GET_STATE. Each request has a fresh nonce and a retry timer. When the
source is the replica itself (the primary selected its own offer) it loads
the range from its own store instead. An epoch or warm-up transfer from
another replica gives its source up when `TARGET_PATIENCE` (3) fetches in
a row expire unanswered, and restarts discovery at the next member; other
transfers keep their source. STATE_UNAVAILABLE restarts selection.

**Compare.** The chunk's overlap with the local written log is compared
entry by entry, from the cache, or with a comparison LOAD for the entries
the cache lacks. While that load is out the phase does not move, so its
answer is always compared at the offset it was issued for.

**Append.** The chunk from its first differing entry is stored in one
transaction: a TRUNCATE when it replaces local entries, the APPEND, and a
hard state whose commitment is the selected one, held between
`stable_commit` and the chunk's last op. Replaced entries' waiting routes
are answered NOT_PRIMARY. The entries go into the cache, and a RECONFIGURE
of the current epoch in the chunk sets `proposed_boundary`.

**Restarting selection.** `restart_selection` restarts the round that made
the target: the next view for a primary target, a new recovery for a
recovery target, a catch-up discovery at the primary for a backup or
catch-up target, a warm-up for a warm-up target, or the epoch transfer at
the next donor.

### Offers and the fetch server

`offer_current` returns a retained offer of the current safe revision,
renewing its expiry, or makes one. To make one it takes a free or expired
idle slot, else evicts the idle slot that expires first. It copies the
epoch, the state at `(incarnation, safe_sequence)`, and the published
checkpoint with its lease, pinning the checkpoint image on a full member.
A log that begins past op 1 without a checkpoint fails the replica.
`offer_find` finds a live slot by revision, refusing another incarnation.

An offer slot is referenced by the view round's local offer, by the best
offer or target when they are local, by each server slot using it, and by
each SEND carrying it until that send completes (`TAG_OFFER_SEND` holds the
slot index). Idle slots expire after `transfer_timeout_ns`.

The fetch server (`receive_fetch`, `server_poll`):

1. A request is served if the module is enabled, the replica is ready, or
   it is TRANSITIONING with a safe hard state. A duplicate (same peer and
   nonce) is dropped. With no free slot, or no offer to give, the request
   is not consumed and the core reports input blocked.
2. A RECOVERING replica drops discovery requests. A discovery gets the
   current offer. A range request gets its named revision if live and the
   range lies inside it; otherwise STATE_UNAVAILABLE with the current offer.
3. A nonempty range is loaded from the offer's revision, bounded by the
   request's byte limit less the manifest, its entry limit, and the free
   payload budget; the slot waits while less than one command fits. A
   RETRY completion retries on the timer.
4. The reply is NEW_STATE, LOG for GET_LOG, or STATE_UNAVAILABLE; its
   number is the offer's last op. It carries the offer's and the loaded
   entries' leases.

### Boot restore

`vsr_transition_boot_loaded` runs once a store is recovered:

1. A recovered checkpoint is handed to `vsr_checkpoint_recover`; refusal
   fails the replica.
2. RETIRED stays RETIRED.
3. A learner in a STEADY epoch starts a warm-up; a learner in an unfinished
   installation restores toward TRANSITIONING.
4. Replicated durability, or a RECOVERING record, starts quorum recovery.
5. Otherwise boot restore runs toward the recorded state, with replay on.

`vsr_transition_boot_missing` runs when there is no store: a seed epoch
above zero starts the hinted warm-up above; a JOIN start or a replica
absent from its seed starts a warm-up; any other member starts quorum
recovery.

`boot_restore_poll` installs genesis state when no checkpoint was
recovered, waits for the checkpoint module, application and a full
member's `applied_needed`, loads the last log entry when an uncommitted
suffix's tail is not cached, then enters the recorded state: NORMAL,
VIEW_CHANGE in the recorded view, or TRANSITIONING.

`applied_needed` is `stable_commit`, except for a replica that is not a
full member of the current group but is a witness there or was a full
member of the previous group: it needs only through the epoch boundary.

### Epoch hooks

The epoch module drives the handoff (see [epochs.md](epochs.md)). It calls:

- `vsr_transition_epoch_fence`: before entering a learned epoch whose
  boundary is past local commitment, persist the old epoch as a RECOVERING
  hard state once no store, application or result is in flight. It sets
  the state RECOVERING and returns true once that store is safe. A hinted
  replica with nothing stored needs no fence.
- `vsr_transition_epoch_entered`: entering an epoch ends the round
  (invariant 12) and consumes the fence.
- `vsr_transition_epoch_recover`: a replica owing a quorum recovery that is
  a member of the learned epoch, with `f > 0` there, restarts recovery in
  that epoch, with the boundary as committed floor. It returns false
  otherwise, and the single-donor transfer applies.
- `vsr_transition_epoch(peer, boundary)`: start an epoch discovery at
  `peer`, state TRANSITIONING, floor at least the boundary, replay off.
- `vsr_transition_busy`: a target, a boot restore or a round is running.
  The epoch module installs only when it is false; the checkpoint module
  defers a witness's adoption of an advertised anchor while it is true.
- `vsr_transition_hard`: adjusts a hard state built here or by the
  checkpoint module. A RECOVERING record stays RECOVERING while the replica
  recovers; otherwise a TRANSFERRING epoch whose boundary is past the
  record's commitment is recorded TRANSITIONING.

A transfer for an epoch, or a recovery inside a TRANSFERRING epoch, ends at
replay with the state TRANSITIONING and no round; the epoch module then
installs.

When the replica's epoch has a previous group, a message from an older
epoch that is a fetch, or comes from a member of either group, sets a
redirect: once the boundary is committed and the hard state safe, the
replica sends that peer NEW_EPOCH with its epoch.
One redirect is pending at a time; a later one replaces it.

## Edges

- **Extension** (`src/extension.c`, [overview.md](overview.md)): calls
  `vsr_transition_event` after the epoch module and before checkpoints and
  reads; polls it after the epoch module; routes completions by tag range;
  takes the minimum of its deadline and min-sequence with the others';
  stops it after the epoch module; allows application only when
  `vsr_transition_apply_allowed`.
- **Replication** (`src/protocol.c`, [replication.md](replication.md)):
  this module reads and writes the replication state (`log_end`,
  `written_end`, `stable_*`, `desired_commit`, the hard-state flags,
  `replay`, routes, its election timer), and calls `vsr_protocol_store`,
  `vsr_protocol_emit`, `vsr_protocol_log_*`, `vsr_protocol_load_log`,
  `vsr_protocol_hard`, `vsr_protocol_configuration`,
  `vsr_protocol_history_changed`, `vsr_protocol_nonce`,
  `vsr_protocol_ready`, `vsr_protocol_available_bytes` and
  `vsr_protocol_normal`. Replication persists a dirty hard state, applies
  committed entries (before it is ready only while `replay` is on, and
  only while application is allowed), and receives only the messages this
  module leaves unconsumed.
- **Checkpoints** (`src/checkpoint.c`, [checkpoint.md](checkpoint.md)):
  `vsr_checkpoint_published` for offers and local anchors;
  `vsr_checkpoint_pin`/`unpin` for offer images; `vsr_checkpoint_adopt`,
  `cancel_adoption`, `busy` and `adoption_status` in the snapshot phase and
  boot restore; `vsr_checkpoint_recover` at boot;
  `vsr_checkpoint_revision_ready` before an offer. The checkpoint module
  calls `vsr_transition_hard`, and consults `vsr_transition_busy` before a
  witness adopts an advertised anchor.
- **Epochs** (`src/epochs.c`, [epochs.md](epochs.md)): the hooks above.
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
  comparison load returning no entries or more than were asked.
- **View exhaustion** (`VSR_FAILURE_EXHAUSTED`): no view left after the
  current one.
- **RETRY** completions clear the load and are reissued by the next poll;
  a server load retries on its timer.
- **Lease retain failures** have already failed the engine; the code
  leaves state as it was.
- **Lost messages** are covered by retry timers on every request
  (START_VIEW_CHANGE, DO_VIEW_CHANGE, RECOVERY, discovery, fetch) and by
  the election timer on view-change and catch-up rounds. START_VIEW and
  the PREPARE_OK after a transfer are sent once.
- **Stale offers**: STATE_UNAVAILABLE, an adoption failure, or an
  exhausted epoch or warm-up donor restart selection rather than
  substituting another history.
- `vsr_transition_stop` ends the round and releases every server slot and
  offer.

## Tests that prove it

- `tests/integration/view_change_edges.c`: a recovering would-be primary,
  clock skew and interrupted views, timers before the first TIME,
  unavailable and expired offers, lowest-source ties, view exhaustion,
  ignored messages, duplicate START_VIEW, restart while recovering, learner
  donor rotation.
- `tests/integration/transitions.c`: a catch-up keeps the vote
  (`intact_gap_keeps_vote`), an interrupted transfer keeps its suffix,
  the recovered reconfiguration fence, batched transfer.
- `tests/integration/offers.c`: the fetch server's discovery and ranges,
  renewal, expiry, saturation, offers before TIME, stop while serving.
- `tests/integration/lifecycle.c`: stop and failure matrices, completion
  validation, crashes during append and snapshot, a late fetch after the
  source's offer timed out.
- `tests/integration/transfer_audit.c`: an offer made after a trim
  completes.
- `tests/integration/epochs.c`: handoff through these hooks.
- Regressions: `anchor_behind_applied` (the snapshot phase's applied
  exception), `compare_load_order` (one comparison load),
  `witness_prefix`, `transfer_anchor` and `recovery_coverage` (witness
  anchors), `recovery_into_handoff`, `epoch_announcement_recovery` and
  `review_epoch_recovery_vote` (invariant 9 across epochs),
  `learner_follows` and `learner_restart` (warming),
  `boundary_from_view_change` (invariant 12),
  `view_change_minimum` (transfer under the minimum budget).
- `tests/fuzzy/cluster.c` runs whole clusters under seeded random
  schedules and faults; most regressions above came from its seeds.

## Known limits

- A catch-up or view-change transfer that outlasts `view_timeout_ns`
  starts the next view, however much it has progressed
  ([open/catchup-election-timeout](../open/catchup-election-timeout.md)).
- A replica recovering from a lost store reports a deadline at or before
  the TIME it has just consumed while its hard-state STORE is outstanding,
  so a host that wakes at the deadline spins
  ([open/recovery-deadline-spin](../open/recovery-deadline-spin.md)).
- One target, one discovery peer and one redirect at a time; up to
  `limits.transfers` offers and server slots.
- With `f = 0` a replica that lost its state cannot recover: `n`
  responses from `n - 1` peers never form ([DESIGN.md](../../../DESIGN.md)
  "Replication and recovery").
