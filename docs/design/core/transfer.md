# Discovery and state transfer

Covers: nothing; [transition.md](transition.md) covers the module's files and links this doc.
Contract: `include/vsr.h`; docs/protocol.md "Preparation and view change", "Restart and persistence", "Checkpoints and immutable offers"; docs/vsr-api.md "Log and checkpoint transfer"
Tests: `tests/integration/transitions.c`, `tests/integration/offers.c`, `tests/integration/transfer_audit.c`, `tests/regression/anchor_behind_applied.c`, `tests/regression/compare_load_order.c`, `tests/regression/witness_prefix.c`, `tests/regression/transfer_anchor.c`, `tests/regression/recovery_coverage.c`, `tests/regression/seeded_recovery.c`, `tests/regression/learner_follows.c`, `tests/regression/learner_restart.c`, `tests/regression/learner_settles.c`, `tests/regression/view_change_minimum.c`, `tests/integration/view_change_edges.c`, `tests/regression/held_store_deadline.c`, `tests/regression/witness_recovery.c`, `tests/regression/restart_without_refill.c`, `tests/integration/full_log.c`, `tests/regression/handoff_refuses_discovery.c`, `tests/regression/donor_changes_view.c`, `tests/regression/promoted_witness.c`, `tests/regression/stuck_backup_messages.c`, `tests/regression/restart_seed.c`, `tests/regression/check_epoch_in_handoff.c`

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
| warm-up | a learner's boot, a boot with no store that cannot recover, `warm_poll`, a restarted warm-up target, also one that was to settle a debt | the primary, then the current group's full members in turn | `TARGET_WARM` | until `warmed` |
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
  epoch round the offer must not be partial and its last normal view must be
  the message's view too. A reply from a lower view is dropped.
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
  is the epoch's initial view, until it has the whole offered history (see
  "State transfer"). For a partial boundary offer this keeps it in the
  initial view.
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
  replica WARMING with no round. While the learner owes a quorum recovery, every
  other idle heartbeat starts a round that asks the whole group instead. Its warm-up
  comes from the primary's offer and can settle the debt
  ([recovery.md](recovery.md) "Settling a learner's debt").
- **No store, later seed.** If the seed names an epoch above zero,
  `vsr_transition_boot_missing` starts a warm-up with
  `uninitialized_hint`. Discovery then runs without a safe hard state, and
  accepts an offer whose current membership equals the seed's. It adopts
  the offered epoch as TRANSFERRING and the offered view, with last normal
  view zero because it has no history yet, and only then marks its identity
  and hard state for writing.
  A replica started with RECOVER that is a member of that epoch then
  begins a quorum recovery there instead of transferring, and tells the epoch
  module (`vsr_epochs_discovered`), which installs the epoch. One that isn't
  goes on warming up, and owes the recovery until it settles it.

### The question to the seed

A replica whose epoch is older than its seed's asks the seed's members for the way to
the group
([decisions/restarted-replica-asks-its-seed](../decisions/restarted-replica-asks-its-seed.md)).
`seed_poll` sends the GET_STATE of a discovery, at once when the replica has a clock and
then every `retry_ns` (`seed_at`), to each member of the seed but itself in turn
(`seed_cursor`). Like a discovery it needs a safe hard state and a free SEND, and it
doesn't ask while STARTING, when the answer would be dropped (`asks_seed`).

It belongs to no round, and no round's end touches it. The answer it is after is the
NEW_EPOCH of a member in a later epoch, which the epoch module takes from any member of
the seed ([epochs.md](epochs.md) invariant 1). A member of the replica's own epoch
answers with an offer instead. The question's nonce is kept nowhere, so that offer
matches neither a discovery nor a target and is dropped. To that member the question is
a discovery like any other, so it may take a checkpoint for a full member that asks
([checkpoint.md](checkpoint.md) "Capture").

### State transfer

`select_best` turns the best offer into the target, starting at `drain`.
`target_poll` runs one phase step per poll:

| Phase | Waits for | Does | Next |
| --- | --- | --- | --- |
| drain | no store in flight, application idle, no results pending, no log load | drops proposals past `written_end` not yet issued to the store, answering their routes NOT_PRIMARY; truncates nothing stored ([decisions/transfer-keeps-suffix](../decisions/transfer-keeps-suffix.md)) | snapshot |
| snapshot | the checkpoint module and any anchor comparison | adopts a checkpoint if needed, or RESTOREs the proved base of a foreign join, then sets the fetch cursor | prefix or fetch |
| prefix (foreign only) | the local entry name and a one-entry response from the selected revision | checks the end of the overlap, then bisects on mismatch to retain the common prefix | fetch |
| fetch | the previous store safe; one fetch or load at a time | requests the next chunk if it may fit; at the selected log end truncates any longer local tail, then sets the target commitment and turns replay on | compare, or replay |
| compare | an outstanding comparison load | compares the chunk with the local log | append |
| append | the previous store safe | stores the chunk from its first differing entry, as far as there is room | fetch |
| replay | hard state safe, the selected log stable, the floor stable, application, results and checkpoint idle, no later epoch's descriptor waiting for its fence, a full member's replay (`replayed`, below), and its checkpoint when it is short of room | persists NORMAL with `last_normal_view = view`, persists a later-number warm-up in a nonvoting record, or hands the result to the epoch module; an epoch transfer takes the offer's last normal view and its primary, and marks the hard state dirty | normal, or none |
| normal | that store safe | ends the round, releasing the best and local offers; marks START_VIEW (primary) or PREPARE_OK (others) pending; turns replay off; calls `vsr_protocol_normal`, which doesn't enter NORMAL while a later epoch's descriptor waits for its fence ([epochs.md](epochs.md) invariant 3) | none |

**Snapshot within one restart number.** The target adopts the offer's checkpoint when it is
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

For a [foreign target](restart.md#joining-a-later-number), none of these shortcuts
can take an old checkpoint on the strength of the old commitment or application.
The target proves the local base against the offer, or takes the donor's checkpoint
or genesis. It always RESTOREs the chosen base, even a local image, then probes any
retained overlap. It cannot adopt an older-number offer instead.

The phase waits while a STEADY record isn't taken into memory
(`vsr_epochs_settling`): the role that the adoption would leave the replica in is
about to change.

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
anywhere in the chunk, the matching entries included, sets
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
entry below the cursor was compared with the source's or is vouched for by the
retained anchor, so the replica raises its commitment to the lesser of the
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

Each epoch transfer starts with a committed floor at the boundary, plus what
the replica knows committed in that same restart number. What an earlier donor
said doesn't count any more: it may be gone, and the one left may know less.

An epoch transfer within one restart number that gives its donor up asks no
other if the replica's own history is enough (`installs_own_history`). The fetch phase has been reached, so
the checkpoint is installed. The log is committed and stored through the
boundary, and the replica holds the full role if the epoch makes it full. The
round then ends like one that has the whole history, with its replay (see
"State transfer"), and the epoch module, which waits in `EPOCH_CATCHUP`, installs
that history in the epoch's initial view. A member that owes a quorum
recovery goes on asking. With `f = 0` it may have voted in the epoch, so it
needs a donor's whole log.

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
[transition.md](transition.md)), not while the view names a later number than
the last normal view. It returns a live retained offer of the
current safe revision, renewing its expiry, or makes one. To make one it
takes a free or expired idle slot, else evicts the idle slot that expires
first, expired or not; with every slot referenced it makes none. It copies
the epoch and the state at `(incarnation, safe_sequence)`: the view, last
normal view, `stable_commit` as committed, `log_begin` and `stable_end` as
log end, plus `survived`, `origin` and `partial`. A chunk for the same
revision must match these fields (`same_offer`). The offer copies the
published checkpoint with its lease, pinning the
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
   checkpoint. A replica in quorum recovery can offer only if its view and
   last normal view name the same restart number, its phase is INSTALLED,
   and its published checkpoint, if any, is at or below the boundary. It
   offers a partial history with `committed = boundary`, `log_end = boundary + 1`,
   and the epoch's initial view in that number as `last_normal_view`. Only
   eligible epoch discovery accepts this offer. A range request gets its
   named revision if live, in the current restart number, and the range
   lies inside it; otherwise the server uses STATE_UNAVAILABLE with a current
   offer if it can make one. If the number changes before a retained response
   is sent, the server drops that earlier-number response.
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

- A new primary's own transfer that outlasts `view_timeout_ns` starts the
  next view, however much it has progressed.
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
