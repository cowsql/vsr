# Discovery and state transfer

Covers: nothing; [transition.md](transition.md) covers the module's files and links this doc.
Contract: `include/vsr.h`; docs/protocol.md "Preparation and view change", "Restart and persistence", "Checkpoints and immutable offers"; docs/vsr-api.md "Log and checkpoint transfer"
Tests: `tests/integration/transitions.c`, `tests/integration/offers.c`, `tests/integration/transfer_audit.c`, `tests/regression/anchor_behind_applied.c`, `tests/regression/compare_load_order.c`, `tests/regression/witness_prefix.c`, `tests/regression/transfer_anchor.c`, `tests/regression/transfer_skips_committed.c`, `tests/regression/recovery_coverage.c`, `tests/regression/seeded_recovery.c`, `tests/regression/learner_follows.c`, `tests/regression/learner_restart.c`, `tests/regression/view_change_minimum.c`, `tests/integration/view_change_edges.c`, `tests/regression/held_store_deadline.c`, `tests/regression/witness_recovery.c`, `tests/regression/restart_without_refill.c`, `tests/integration/full_log.c`, `tests/regression/handoff_refuses_discovery.c`, `tests/regression/donor_changes_view.c`, `tests/regression/promoted_witness.c`, `tests/regression/stuck_backup_messages.c`, `tests/regression/restart_seed.c`, `tests/regression/check_epoch_in_handoff.c`

## Purpose

This doc says how the transition module finds, fetches, installs and serves
a history:

- discovery, which asks one peer for its current offer, for a catch-up, a
  warm-up or a new epoch;
- state transfer, which installs the selected offer: checkpoint, log
  suffix, commitment, replay;
- the offers a replica retains and the fetch server that answers from them.

[transition.md](transition.md) holds the rest of the module: its numbered
invariants, its state and how it is driven, the rounds that start a
transfer, the stored and wire forms, the edges, the failure handling and
what each test proves.

## How it works

### Discovery, catch-up and warming

Discovery asks one peer for its current offer: GET_STATE with revision zero,
one entry and `command_bytes + manifest_bytes` bytes. `begin_discovery`
starts it for a catch-up (`ROUND_CATCHUP`, state VIEW_CHANGE) or a warm-up
(`ROUND_WARM`, state WARMING); `vsr_transition_epoch` starts it for an
epoch (`ROUND_EPOCH`).

| Round | Started by | Peer, then on each retry | Goal | Rebuild |
| --- | --- | --- | --- | --- |
| catch-up | a PREPARE or COMMIT of a higher view, past the log end (unless for lack of room, [decisions/dropped-entries-are-no-gap](../decisions/dropped-entries-are-no-gap.md)), or received outside NORMAL; a restarted backup or catch-up target | the primary, on every retry | `TARGET_CATCHUP` | no |
| warm-up | a learner's boot, a boot with no store that cannot recover, `warm_poll`, a restarted warm-up target | the primary, then the current group's full members in turn | `TARGET_WARM` | until `warmed` |
| epoch | the epoch module, a restarted epoch target | the given peer, then full members of both groups in turn | `TARGET_EPOCH` | yes |

- A catch-up marks the hard state dirty, persisting a VIEW_CHANGE fence:
  the replica keeps its vote, since its history is intact
  ([decisions/catchup-keeps-vote](../decisions/catchup-keeps-vote.md)).
  The gap message sets the view and the primary to its own and raises the
  committed floor to its commit number; a further gap in the same view
  only raises the floor. A catch-up has an election timer, which its
  progress renews (see "State transfer"). A warm-up and an epoch discovery
  have none.
- A reply is accepted only while no target is active and the discovery is
  outstanding, as NEW_STATE from the asked peer, with the discovery nonce,
  no entries, `first = next = 0`, a compatible offer whose view is the
  message's view, and a committed position at or above the floor. Outside an
  epoch round the offer's last normal view must be the message's view too, so
  a sender that isn't NORMAL is refused. A reply from a lower view is dropped.
  It sets the view and primary and, except in a warm-up round, whose peers are
  chosen among full members, needs the reply to come from that primary. It
  then selects the offer and, outside a warm-up, marks the hard state dirty so
  the adopted view is persisted. Any other reply is dropped; the retry
  timer asks again.
- An epoch round takes the offer of any full member of either group, also of
  one that is changing view
  ([decisions/handoff-takes-any-donors-history](../decisions/handoff-takes-any-donors-history.md)).
  The view it would stand in is the offer's last normal view, and only an offer
  with a lower one than its own view is dropped. It leaves its own view, which
  is 0 since it entered the epoch, until it has the whole history (see "State
  transfer").
- A witness that the epoch makes a full member needs a donor's checkpoint for the
  application's state, and it may have trimmed its own log up to an anchor that this
  donor is behind. It drops an offer whose checkpoint doesn't reach the beginning of
  its log (`offer_reaches`), and the next retry asks the next full member. An offer
  without any checkpoint counts only if the witness has no anchor, since a full
  member trims its log up to what it has published. No offer counts while a TRIM or
  an anchor from before the epoch is still under way. Whoever it asks takes a
  checkpoint that reaches (see "Offers and the fetch server")
  ([decisions/promoted-witness-waits-for-checkpoint](../decisions/promoted-witness-waits-for-checkpoint.md)).
- **Warming.** A learner is WARMING. `warm_poll` starts a warm-up discovery
  once a heartbeat while it is idle, its hard state safe, and no boot
  restore runs. Until `warmed` is set a warm-up rebuilds: it installs a
  checkpoint even when its own is as new. `warmed` is set when a warm-up,
  an epoch transfer or a recovery inside a handoff reaches replay, and when
  boot restore completes. Later warm-ups do not rebuild, and fetch from
  past the learner's committed prefix. A completed warm-up leaves the
  replica WARMING with no round. Warm-up does not clear a quorum recovery debt
  ([recovery.md](recovery.md) "Learners").
- **No store, later seed.** If the seed names an epoch above zero,
  `vsr_transition_boot_missing` starts a warm-up with
  `uninitialized_hint`. Discovery then runs without a safe hard state, and
  accepts an offer whose current membership equals the seed's. It adopts
  the offered epoch as TRANSFERRING and the offered view, with last normal
  view zero, and only then marks its identity and hard state for writing.
  A replica started with RECOVER that is a member of that epoch then
  begins a quorum recovery there instead of transferring, and tells the epoch
  module (`vsr_epochs_discovered`), which installs the epoch. One that isn't
  goes on warming up and still owes the recovery after warm-up.

### Questions for a later descriptor

A replica whose epoch is older than its seed's asks the seed's members for the way to
the group
([decisions/restarted-replica-asks-its-seed](../decisions/restarted-replica-asks-its-seed.md)).
A durable member that boots from a debt-free RECOVERING fence asks the members of
its recorded group, even when the seed is no newer. If the seed is newer, it asks
both groups.

`descriptor_poll` sends the GET_STATE of a discovery when the replica has a clock,
then every `retry_ns` (`descriptor_at`). It rotates through the eligible groups'
members (`descriptor_cursor`), skipping itself. It needs a safe hard state and a
free SEND, and doesn't ask while STARTING, when the answer would be dropped.

The question belongs to no round, and its nonce is not kept. A reply with an offer
matches neither a discovery nor a target. A member of the replica's own epoch sees
an ordinary discovery, so it may take a checkpoint for a full member that asks
([checkpoint.md](checkpoint.md) "Capture"). A member of a later epoch replies with
NEW_EPOCH; the epoch module validates the descriptor as usual
([epochs.md](epochs.md) invariant 1). Entering a later epoch consumes the restored
fence and stops the questions to the recorded group; the seed still applies if it
is newer.

### State transfer

`select_best` turns the best offer into the target, starting at `drain`.
`target_poll` runs one phase step per poll:

| Phase | Waits for | Does | Next |
| --- | --- | --- | --- |
| drain | no store in flight, application idle, no results pending, no log load | drops proposals past `written_end` not yet issued to the store, answering their routes NOT_PRIMARY; truncates nothing stored ([decisions/transfer-keeps-suffix](../decisions/transfer-keeps-suffix.md)) | snapshot |
| snapshot | the checkpoint module | adopts a checkpoint if needed, then sets the fetch cursor | fetch |
| fetch | the previous store safe; one fetch or load at a time | requests the next chunk if it may fit; at the selected log end truncates any longer local tail, then sets the target commitment and turns replay on | compare, or replay |
| compare | an outstanding comparison load | compares the chunk with the local log | append |
| append | the previous store safe | stores the chunk from its first differing entry, as far as there is room | fetch |
| replay | hard state safe, the selected log stable, the floor stable, application, results and checkpoint idle, no later epoch's descriptor waiting for its fence, a full member's replay (`replayed`, below), and its checkpoint when it is short of room | persists NORMAL with `last_normal_view = view`, or ends a warm-up or handoff; an epoch transfer then takes the offer's last normal view and its primary, and marks the hard state dirty | normal, or none |
| normal | that store safe | ends the round, releasing the best and local offers; marks START_VIEW (primary) or PREPARE_OK (others) pending; turns replay off; calls `vsr_protocol_normal`, which doesn't enter NORMAL while a later epoch's descriptor waits for its fence ([epochs.md](epochs.md) invariant 3) | none |

**Snapshot.** The target adopts the offer's checkpoint when it is
rebuilding, or when the checkpoint is newer than the local published one.
A checkpoint names the epoch it was taken in, so the entry it closes with is
known by its op, view and epoch, whatever epoch the replica is in now
(`anchor_retained`). These exceptions apply:

- Unless rebuilding, a full member whose application has already applied
  the checkpoint's op keeps its state; INSTALL never moves the application
  behind what it has applied.
- A witness keeps its prefix when the offer has no checkpoint, or when the
  checkpoint is at or below its `stable_commit`.
- Unless rebuilding, a replica that adopts in the role it already has (so not
  a promoted witness) keeps its prefix when it holds the very entry the
  checkpoint closes with. It looks for that entry only when it lies in its
  readable written log (`readable_begin <= op < written_end`), from the
  cache or with one anchor LOAD; a NOT_FOUND, or a load returning other
  than that one entry, counts as not held. A full member then applies the
  prefix from its own log. It must not depend on the image, whose only copy
  may have been lost with its owner
  (decisions/witness-recovers-after-full-members).
- A recovery of a full member that holds that entry goes back to its own
  checkpoint instead of the offered newer one, or to genesis if it has none, and
  replays its own log (`keeps_history`). It needs that checkpoint's image held
  and on media, or a log that begins at op 1 (`vsr_checkpoint_rebuilds`). So it
  issues no RESTORE, which would drop the client records of results that the log
  holds. A further round takes the newer one after all if a CHECK_EPOCH holds the
  application (`held`): the round before lacked the room to end
  ([decisions/replay-keeps-stored-results](../decisions/replay-keeps-stored-results.md)).
- A rebuilding target installs nothing on an application that already runs on
  from the replica's own checkpoint, or from genesis, and has reached what it
  would install (`application_ahead`). That holds in a further round of the same
  recovery, warm-up or epoch transfer (`rebuilt`), and in a recovery that may keep
  its own history as above. The first round of an epoch transfer installs.
- On a full member, a newer local checkpoint at or below the selected
  committed position replaces an older or absent selected one.
- In an epoch transfer or a recovery, a replica that is a full member of
  the current group adopts as a full member, so a promoted witness rebuilds
  application state. What it selected reaches its log, so the RESTORE leaves no gap.

The phase waits while a STEADY record isn't taken into memory
(`vsr_epochs_settling`): the role that the adoption would leave the replica in is
about to change.

`vsr_checkpoint_adopt` returning AGAIN waits; an error, or a failed
adoption seen once the module is idle, restarts selection. The fetch
cursor then starts at the later of both log begins, raised past the local
published checkpoint's op if there is one. A new primary, a backup taking
START_VIEW, a catch-up and a warmed learner also start past their own
`stable_commit`: the selected history agrees through that entry. A rebuilding
transfer (recovery, epoch transfer or initial warm-up) takes no such shortcut
([decisions/transfer-skips-committed](../decisions/transfer-skips-committed.md)).
A cursor equal to the selected log end needs no fetch; one beyond it fails the
replica. The cursor does not advance replay or commit notification.

**Fetch.** The target asks its source for `[next, log_end)` at the selected
revision, sized by `fetch_budget`
([decisions/fetch-sized-from-free-budget](../decisions/fetch-sized-from-free-budget.md)).
A view-change target (primary or backup) sends GET_LOG; the others send
range GET_STATE. Each request has a fresh nonce and a retry timer. When the
source is the replica itself (the primary selected its own offer) it loads
the range from its own store instead, with no retry timer. An epoch or
warm-up transfer from another replica gives its source up when
`TARGET_PATIENCE` (3) fetches in a row expire unanswered, and restarts
selection: an epoch transfer asks the next full member of either group, or ends
with the history it has (see "Restarting selection"); a
warm-up asks the primary again and then rotates on its retries. Other
transfers keep their source. STATE_UNAVAILABLE restarts selection. A reply
that fails invariant 5 of [transition.md](transition.md) goes on to
discovery, which drops it while a target is active; the fetch's retry asks
again.

**Compare.** The chunk's overlap with the local written log is compared
entry by entry, from the cache, or with a comparison LOAD at the latest
stored revision for the entries the cache lacks. The load is sized by the
free payload budget and `message_bytes`; when it covers part of the
overlap, the comparison resumes past it. While that load is out the phase
does not move, so its answer is always compared at the offset it was
issued for.

**Append.** The chunk from its first differing entry is stored in one
transaction: a TRUNCATE when it replaces local entries, the APPEND, and a
hard state whose commitment is the selected one, held between
`stable_commit` and the chunk's last op. It sets `written_end` and
`log_end` to the chunk's end and `desired_commit` to that commitment.
Replaced entries' waiting routes are answered NOT_PRIMARY. The entries go
into the cache when it has room, and a RECONFIGURE of the current epoch
among the entries taken, the matching entries included, sets
`proposed_boundary`.

An append takes only as many entries as there is room for, those that replace
local ones included, and drops the rest of the chunk. `next` moves past what it
stored. If there is room for none and the first one replaces a local entry, the
append stores the TRUNCATE and the hard state alone. The entries it drops no
longer count in the host's store, whose next number says what that gave back,
and the fetch goes on from there
([decisions/transfer-keeps-suffix](../decisions/transfer-keeps-suffix.md)).

**No room.** While the host has no room for another entry and the next ones would
have to be stored (`target_starves`), the fetch phase asks for nothing
([decisions/full-log-takes-a-checkpoint](../decisions/full-log-takes-a-checkpoint.md)).
A full member replays what it has proven and captures that (`starve`). Every
entry below the cursor agrees with the source: the target has it by local
commitment, by the retained anchor, or from the transfer itself. The replica
therefore raises its commitment to the lesser of the
selected one and the last op before the cursor, whatever the target's goal.
Once that hard state is safe, the application runs through it, and a checkpoint
follows if something is applied since the last one. No chunk is held meanwhile,
and the cursor lies past `stable_commit`, so past what the checkpoint covers:
TRIM moves the log's beginning at most up to it. Once the host reports room the
application is fenced again and the fetch goes on where it stood.

With nothing more to replay or to capture and still no room, the phase waits
`retry_ns` (`room_at`) and restarts selection: the next offer tells how much more
the source has committed. A primary target waits on for its election timer. One
entry can stop the replay, a CHECK_EPOCH of an epoch that isn't STEADY here
([epochs.md](epochs.md)). In a handoff, an epoch transfer ends here with the
replica's own history if that is enough (see "Restarting selection"), and the
entry is applied once the epoch is STEADY. Otherwise, as in a recovery, the rounds
go on until one finds a newer checkpoint of a donor, past that entry, and adopts
it.

With nothing to apply or capture either, the log holds only uncommitted
entries. Between two chunks, with nothing out, the replica stores that tail
again at the log's end, a piece at a time, so that the slots behind it free
(decisions/uncommitted-tail-moves); the host then reports room for the entries
the fetch lacks. A crash between a TRUNCATE that went alone and the end of that
move loses the reason for it. So the first move after a start needs no other one
than this lack of room (`vsr_transition_starves`), and it stores the whole tail
again.

**Replay.** A full member's replay is over once it has applied every committed
entry that it may, through `applied_limit` ([recovery.md](recovery.md) "Boot
restore"), and stored the results. Inside a handoff, while the epoch's phase here
isn't STEADY, it is over at the boundary if that is lower: a CHECK_EPOCH of the
epoch past it waits for STEADY, which needs the transfer to have ended. Commit
notification has then also reached `applied_limit`, so a later boundary among the
rest has been met first. `end_replay` records the commitment as `replay_through`,
and the entries up to there are applied afterwards, with the replay flag
([requests.md](requests.md) "Application and results").

**The election timer.** A catch-up and a backup's transfer after START_VIEW
follow a primary that may be healthy, so progress renews their election
timer, and only a transfer that has stopped moves the group to the next
view ([decisions/transfer-renews-election](../decisions/transfer-renews-election.md)).
Two things restart it, at `view_timeout_ns` from now:

- the replica takes the primary's answer: the offer it selects, or a chunk;
- while no request is out, neither a discovery's nor a chunk's, a PREPARE or
  COMMIT of the replica's view arrives from its primary. The message is
  still consumed.

While a request is out only its answer renews the timer, so a primary that
sends heartbeats but does not serve is replaced. With no request out the
replica is working on what it has (a STORE, an INSTALL, replay), and a
primary that dies meanwhile sends no heartbeats, so the timer runs out. A
new primary's own transfer is not renewed. A selected checkpoint's FETCH is
the checkpoint module's, so it counts as the replica's own work.

A catch-up or backup target that restarts selection, after
STATE_UNAVAILABLE or a failed adoption, begins a new catch-up, whose timer
starts afresh like any other's. While that catch-up waits to ask, no request
is out, so the primary's heartbeats renew the timer.

**Restarting selection.** `restart_selection` restarts the round that made
the target: the next view for a primary target, a new recovery for a
recovery target, a catch-up discovery at the primary for a backup or
catch-up target, a warm-up for a warm-up target, or the epoch transfer at
the next donor.

Each epoch transfer starts with a committed floor of the boundary and what the
replica's own log knows to be committed. What an earlier donor said doesn't
count any more: it may be gone, and the one left may know less.

An epoch transfer that gives its donor up asks no other if the replica's own
history is enough (`installs_own_history`). The fetch phase has been reached, so
the checkpoint is installed. The log is committed and stored through the
boundary, and the replica holds the full role if the epoch makes it full. The
round then ends like one that has the whole history, with its replay (see
"State transfer"), and the epoch module, which waits in `EPOCH_CATCHUP`, installs
that history in view 0. A current member that owes a quorum recovery does not
start an epoch transfer, even with `f = 0`: it may have voted in the epoch.

But for the next view, which is another member's turn and starts at once, the
new round asks nobody before `retry_ns` has passed (`pause_round`). What refused
the selected history, a peer or the host's FETCH or SNAPSHOT_SYNC, is likely to
refuse it again at once, and a round costs every member it asks a reply. One rule holds for every
failure: STATE_UNAVAILABLE, an adoption that failed, entries that don't fit, an
epoch or warm-up donor given up, and a recovery that must run again because its log ends in an undecided
boundary. A round that fails over and over stores nothing new either
([decisions/unchanged-hard-state-not-stored](../decisions/unchanged-hard-state-not-stored.md)).

### Offers and the fetch server

`offer_current` makes an offer only from a settled state (invariant 7 of
[transition.md](transition.md)). It returns a live retained offer of the
current safe revision, renewing its expiry, or makes one. To make one it
takes a free or expired idle slot, else evicts the idle slot that expires
first, expired or not; with every slot referenced it makes none. It copies
the epoch and the state at `(incarnation, safe_sequence)`: the view, last
normal view, `stable_commit` as committed, `log_begin` and `stable_end` as
log end. It copies the published checkpoint with its lease, pinning the
checkpoint image on a full member. A log that begins past op 1 without a
checkpoint fails the replica. `offer_find` finds a live slot by revision,
refusing another incarnation.

An offer slot is referenced by the view round's local offer, by the best
offer or target when they are local, by each server slot using it, and by
each SEND carrying it until that send completes (`TAG_OFFER_SEND` holds the
slot index). Idle slots expire `transfer_timeout_ns` after they were made
or last renewed, by `offer_current` or by a fetch they serve; the poll
releases one expired idle slot at a time.

The fetch server (`receive_fetch`, `server_poll`):

1. A request is served if the module is enabled, the replica is ready, or
   it is TRANSITIONING with a safe hard state; otherwise it is consumed and
   dropped. A duplicate of a request still held in a slot (same peer and
   nonce) is dropped. With no free slot, or no offer to give, the request is
   consumed and dropped; the fetching replica asks again after `retry_ns`
   ([decisions/messages-dropped-not-refused](../decisions/messages-dropped-not-refused.md)).
2. A discovery from a peer that the group names full may make this replica take a
   checkpoint (`vsr_checkpoint_ask`, [checkpoint.md](checkpoint.md) "Capture"). It
   gets the current offer at once all the same, and a later one brings the new
   checkpoint. A RECOVERING replica makes no offer for a discovery. A range request gets its named revision if live and the
   range lies inside it; otherwise STATE_UNAVAILABLE with the current offer.
3. A nonempty range is loaded from the offer's revision, bounded by the
   request's byte limit less the manifest, its entry limit, and the free
   payload budget; the slot waits while less than one command fits. A
   RETRY completion retries on the timer.
4. The reply is NEW_STATE, LOG for GET_LOG, or STATE_UNAVAILABLE; its
   number is the offer's last op. Its chunk echoes the nonce and `first`
   and carries the offer and the loaded entries; `next` is the load's
   `next`, the requested end when nothing was loaded, or `first` for
   STATE_UNAVAILABLE. The server does not check what its store loaded;
   the requester does. The send carries the offer's and the loaded
   entries' leases, and a send the output refuses is retried by the next
   poll.

## Known limits

- A new primary still has only `view_timeout_ns` to install the history. It
  fetches entries it lacks and compares any uncommitted overlap; neither
  cost grows with the length of the committed prefix it already holds. If
  the transfer takes too long, the next view starts despite its progress.
- Nothing bounds how many times a catch-up restarts selection, once in
  `retry_ns` at most. A primary that
  answers every discovery but refuses every range with STATE_UNAVAILABLE, or
  whose checkpoint never installs, keeps the replica in its view, catching
  up, for as long as it goes on.
- A transfer whose log is full of entries that its source hasn't committed
  either asks again, after `retry_ns` each time, until the source has. It may
  take a checkpoint for each part that the source commits meanwhile
  ([open/transfer-checkpoints-unbounded](../open/transfer-checkpoints-unbounded.md)).
  If the source needs this member to commit them, the member moves its tail
  and then has room for what it lacks
  ([decisions/uncommitted-tail-moves](../decisions/uncommitted-tail-moves.md)).
  A tail it can't read doesn't move: its LOAD stays out, and the member
  stands aside
  ([decisions/stuck-disk-stands-aside](../decisions/stuck-disk-stands-aside.md)).
- A promoted witness whose donors are all behind its log waits for one of them to
  take a checkpoint. A donor that lacks the memory defers it
  ([decisions/capture-deferral-under-pressure](../decisions/capture-deferral-under-pressure.md)),
  and the witness waits as long.
- One target, one discovery peer and one redirect at a time; up to
  `limits.transfers` offers and server slots. A catch-up asks only the
  primary it learned; only epoch and warm-up transfers change donors.
