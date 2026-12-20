# Checkpoints

Covers: `src/checkpoint.c`, `src/checkpoint.h`
Contract: `include/vsr.h`; docs/design/model.md "Storage and application state", "Membership and state availability"; docs/protocol.md "Checkpoints and immutable offers"; docs/vsr-api.md "Log and checkpoint transfer", "Application operations and failures"
Tests: `tests/unit/inline_members.c`, `tests/integration/checkpoints.c`, `tests/integration/capture.c`, `tests/integration/snapshots.c`, `tests/integration/failures.c`, `tests/integration/lifecycle.c`, `tests/regression/anchor_behind_applied.c`, `tests/regression/recovery_before_boundary.c`, `tests/regression/recovery_coverage.c`, `tests/regression/transfer_anchor.c`, `tests/regression/trim_resend.c`, `tests/regression/witness_prefix.c`, `tests/regression/witness_stale_anchor.c`, `tests/regression/promoted_witness.c`, `tests/regression/reply_restore.c`, `tests/regression/restore_client_load.c`, `tests/regression/restart_without_refill.c`, `tests/regression/hard_state_continues.c`, `tests/integration/full_log.c`

## Purpose

The checkpoint module is the core's owner of snapshot images and of the
replica's published recovery anchor. It:

- captures a local checkpoint on a full replica when a hint or
  `checkpoint_interval` asks for one, when a full member that copies a history does,
  or when its log has no room left;
- adopts a checkpoint that the transition engine selected (FETCH, SYNC,
  RESTORE, INSTALL), and installs the recovered or genesis checkpoint at
  boot;
- publishes a checkpoint through the store and exposes it as
  `checkpoint_op` and to log offers;
- trims the log behind the published checkpoint;
- drops local images nothing still needs;
- advertises its published image to the group as a retention promise and,
  on a witness, counts other members' promises and publishes a remote
  anchor once enough of them cover it.

What a checkpoint is, the adapter operations it uses and their failure
rules are the public contract; this doc links it and describes how the
module carries it out.

## Invariants

1. **One job at a time.** The module runs at most one capture, adoption,
   recovery install or remote-anchor publication. `stage` is
   `CHECKPOINT_IDLE` otherwise, and `vsr_checkpoint_busy` is true exactly
   when it is not. `vsr_checkpoint_stop` leaves `stage` as it was, so
   `busy` keeps its last answer after a stop.
2. **One slot per snapshot ID.** A slot holds one checkpoint descriptor and
   one retained lease on its payload graph. Adoption reuses the slot that
   already holds the ID, so one ID has at most one local hold and one
   eventual DROP. A CAPTURE that returns an ID another slot holds fences
   the instance with `VSR_FAILURE_SNAPSHOT`.
3. **No FETCH or pin across a DROP.** While a slot's DROP is in flight,
   `vsr_checkpoint_pin` refuses it and `vsr_checkpoint_adopt` returns
   `VSR_AGAIN` for its ID.
4. **What is in use is kept.** DROP never targets the candidate slot or a
   pinned slot. Unless the slot's image is lost (invariant 16), it targets
   no slot while the epoch guard is set, and the published slot only for a
   demoted anchor (invariant 9).
5. **Publication follows a safe store revision.** `published` and
   `status.checkpoint_op` move only when `safe_sequence` reaches the
   sequence of the STORE that published or restored the checkpoint; only
   recovery at boot publishes at once, a checkpoint the store already holds. In
   both durability modes a fresh image is SNAPSHOT_SYNCed before that STORE
   is issued (decisions/checkpoint-media-order).
6. **Trimming follows publication.** TRIM removes only entries at or below
   the published checkpoint's op, and `log_begin` moves only once the TRIM's
   revision is safe. A witness also needs the guard clear and the retained
   prefix covered by `f + 1` full members' advertisements.
7. **Coverage is monotone per epoch and restart number.** Coverage counts
   only advertisements from full members of the current epoch and number.
   A change of either resets the counts and releases the retained remote
   anchor. A replica awaiting the history of a later number neither gives
   nor uses checkpoint coverage promises.
8. **A witness holds at most one remote anchor and publishes it only when
   safe.** It retains an advertised checkpoint beyond its own
   `checkpoint_op` and replaces it only with a smaller one. A held remote
   anchor is always beyond `checkpoint_op`: a publication that moves
   `checkpoint_op` to or past it releases it. The witness publishes it only
   while its op is committed and covered by `f + 1` full members, with the
   guard clear and no transition busy; when short of room, with no start or
   transfer installing (decisions/witness-remote-anchor-publication).
9. **A witness drops a local image only when it is covered.** A published
   slot that still holds a local image on a witness (such as a demoted
   full member's donor image) is dropped once `f + 1` full members cover its op
   and the guard is clear; the slot stays published as a remote anchor.
10. **A witness RESTORE waits for no promises**
    (decisions/witness-restore-without-promises). In ordinary recovery the
    transition module has already waited for the full members that hold the
    prefix (decisions/witness-recovers-after-full-members). A foreign recovery
    does not wait for those additional responses.
11. **The module releases only the fence it took.** It sets
    `application_busy` with `fence_owned` and clears it only through
    `fence_owned`. An adoption holds the fence from `vsr_checkpoint_adopt`
    until it finishes; a capture holds it only while CAPTURE is
    outstanding; INSTALL holds it while outstanding.
12. **Offers never see a revision ahead of the module.**
    `vsr_checkpoint_revision_ready` is false while a publication's STORE is
    safe but not yet published, or a TRIM is safe but `log_begin` has not
    moved.
13. **Revisions the module still reads are not reclaimed.**
    `vsr_checkpoint_min_sequence` holds the CAPTURE's store sequence while
    CAPTURE is outstanding, and the publication sequence while INSTALL is
    pending or outstanding or a foreign RESTORE with an image is in flight.
    A genesis INSTALL holds no image revision.
14. **Capture runs only on eligible progress.** CAPTURE is issued only on a
    full replica whose applied position has reached the current
    epoch boundary, with the application fence free, no pending results,
    client records stored through `applied` and none past it, and the capture
    baseline available
    (decisions/capture-deferral-under-pressure). The replica is also NORMAL,
    or `vsr_transition_capture_allowed` lets it and it is short of room
    (decisions/full-log-takes-a-checkpoint) or a full member has asked for its
    history (decisions/promoted-witness-waits-for-checkpoint).
15. **Stopped means empty.** After `vsr_checkpoint_stop` the module holds
    no slot, lease, remote anchor or fence, polls nothing, sets no
    deadline, reports no published checkpoint and no reclaim floor, and
    ignores completions.
16. **A lost image is only dropped.** An image whose SNAPSHOT_SYNC ended
    `VSR_IO_RETRY` is never synced again, published or restored, and
    `vsr_checkpoint_adopt` returns `VSR_AGAIN` for its ID until its DROP
    has completed (decisions/snapshot-sync-and-drop).

## How it works

### State and memory

`vsr_checkpoint_size` and `vsr_checkpoint_init` lay out one block from the
extension allocator: `struct vsr_checkpoint_state`, which holds one coverage
entry for each of `VSR_MAX_MEMBERS` members inline, then `transfers + 4`
slots. Each part is aligned to `cache_line_bytes` (64 when zero, never less than
`max_align_t`). `vsr_checkpoint_size` returns `VSR_ELIMIT` for a layout
that overflows, or for `transfers + 4` past `UINT32_MAX`;
`vsr_checkpoint_init` leaves a block it cannot lay out untouched.

A slot (`struct checkpoint_slot`) holds:

- the descriptor and its retained lease;
- `used`: the slot is taken; a capture's candidate is taken with no
  descriptor or lease until CAPTURE returns;
- `pins`, the count of log offers that pinned it;
- `local`: the adapter holds a local image for it (CAPTURE, FETCH or a
  recovered full replica's image), so it must be dropped with DROP;
- `durable`: the image needs no SNAPSHOT_SYNC: it has been synced, or it
  is the recovered anchor;
- `lost`: its SNAPSHOT_SYNC ended RETRY, so only a DROP may follow;
- `dropping`: a DROP is in flight.

A slot without `local` is a descriptor only (a witness's remote anchor or a
selected checkpoint not yet fetched) and is released without any adapter
operation.

Two slot indexes matter: `published`, the current anchor, and `candidate`,
the slot the current job works on. The module owns the operation tags
`[512,768)` (`VSR_TAG_CHECKPOINT_FIRST`) and uses six: CAPTURE, FETCH, SYNC,
INSTALL, DROP and ADVERTISE.

### The stages

| Stage | The poll |
| --- | --- |
| `CAPTURE_PENDING` | checks eligibility and capacity, then emits CAPTURE |
| `FETCH_PENDING` | emits FETCH for the candidate |
| `SYNC_PENDING` | emits SNAPSHOT_SYNC for the candidate's image |
| `STORE_PENDING` | emits the STORE that publishes or restores it |
| `STORE_ACTIVE` | waits for that STORE to be safe, then publishes |
| `INSTALL_PENDING` | emits INSTALL |
| `*_ACTIVE` otherwise | waits for the completion |

The `*_ACTIVE` stages of CAPTURE, FETCH, SYNC and INSTALL advance in
`vsr_checkpoint_complete`; `STORE_ACTIVE` advances in the poll, since STORE
completions belong to the replication engine and the module only watches
`safe_sequence`.

### The poll

`vsr_checkpoint_poll` does one unit of work and returns whether it did any.
In order:

1. It resets coverage if the epoch or restart number changed.
2. While a retry is pending (after a failed CAPTURE or DROP, or a lost
   capture), it does nothing until `retry_at` passes, but for one thing: when
   idle, and unless a DROP is what failed, it issues a DROP, so that a lost
   image frees its space before the next CAPTURE. A retry scheduled before the
   core had time gets its `retry_at`, `now + retry_ns`, at the first poll with
   time.
3. A non-idle stage runs its step from the table above and the poll ends.
4. When idle, it tries in turn: the TRIM step, one DROP, a witness's
   remote-anchor publication, the capture trigger, and the advertisement
   step. The first that does work ends the poll. A capture deferred for
   capacity with nothing to evict does none, so the poll goes on to the
   advertisement step.

A stopped module, or one the extension allocator has not placed, polls
nothing and returns false.

### Capture

The trigger fires with the application fence free, no pending results and
client records stored through exactly `applied`, when a capture is due
(`capture_due`), for one of three reasons. A replica that restarted inside a handoff
can be NORMAL with records past `applied` that its replay has yet to reach: an image
then would hold them.

- The replica is full and normal, `applied` has reached the epoch boundary, and
  `checkpoint_requested` is set (by a CHECKPOINT event; witnesses ignore the
  event) or `applied` is `checkpoint_interval` past `checkpoint_op` (an
  interval of zero turns that off).
- A checkpoint would empty a log without room (`relief_due`,
  [decisions/full-log-takes-a-checkpoint](../decisions/full-log-takes-a-checkpoint.md)):
  `vsr_protocol_short` holds and something is applied past `checkpoint_op`
  (`vsr_checkpoint_relief`), and the transition engine allows one now. In NORMAL
  state `relieved` says that a checkpoint was already published in this short
  period; then another is due only when the log holds nothing past `applied`.
- A full member has asked for this replica's history and may need a checkpoint that
  covers the epoch's boundary (`asked_due`,
  [decisions/promoted-witness-waits-for-checkpoint](../decisions/promoted-witness-waits-for-checkpoint.md)).
  The transition engine tells of each discovery GET_STATE and each RECOVERY
  (`vsr_checkpoint_ask`). One from a peer that the current group names full, once the
  epoch is at least INSTALLED here, is noted for that epoch (`asked_epoch`). The
  replica is full and not RETIRED, `checkpoint_op` is below the boundary, `applied`
  has reached it, and the transition engine allows a checkpoint now. So there is at
  most one for each epoch, and none in the first, whose boundary is 0. It needs the
  whole capture baseline, like a hint's.

If a published checkpoint already sits
at or above `applied`, the request is cleared and the poll goes on to the
advertisement step. Otherwise:

- without the capture baseline, nothing starts and the hint stays set; the
  poll tries one cache eviction (see "Capacity" below) and ends if that
  released an entry, or else goes on to the advertisement step, which needs
  no such capacity;
- without a free slot, nothing starts, the hint stays set and the poll
  goes on to the advertisement step;
- otherwise a free slot is taken as the candidate and the stage becomes
  `CAPTURE_PENDING`.

`capture_poll` checks again. If no capture is due any more, because the replica
has left NORMAL, a transfer has begun or the host has reported room, the slot is released and the
module returns to idle, leaving `checkpoint_requested` as it was. While
the application fence is held, results are pending or client records don't end at
`applied`, it waits. If the baseline is gone it evicts one cache entry, or
releases the slot and returns to idle. Otherwise it
emits CAPTURE with a template (op `applied`, view `applied_view`, the
current epoch descriptor, zero ID and an empty manifest) and the store
sequence `stored_sequence`, reserving `manifest_bytes` for the completion.
If the emit is refused it waits; once emitted, it takes the application
fence and clears `checkpoint_requested`.

On success the module checks that the returned descriptor has the
template's op, view and epoch and that its ID is not held by another
slot, releases the fence, retains the descriptor in the candidate slot as
`local`, and moves to `SYNC_PENDING`. The application runs on meanwhile:
neither the SNAPSHOT_SYNC nor the STORE after it holds the fence. The STORE
is a `VSR_STORE_PUBLISH_CHECKPOINT` carrying the slot's lease, with
`written_end` as the log end. Once safe, the slot becomes `published`, `checkpoint_op`
moves, an advertisement round starts and the module returns to idle. The
slot published before stays used; the DROP step releases it.

A SNAPSHOT_SYNC that ends RETRY loses the image: its slot is marked `lost`,
and the job ends as after a failed CAPTURE. The DROP step drops the image at
once, and after `retry_ns` the trigger captures again, at the position applied
by then.

### Adoption

The transition engine calls `vsr_checkpoint_adopt` once it has chosen a
checkpoint, after it has validated the selected suffix (see
[transfer.md](transfer.md)). The call returns `VSR_AGAIN`, retaining
nothing, while the module is busy, the application fence or results are
pending, a TRIM is pending, the ID's slot is being dropped, no slot is
free, or the lease cannot be retained. It returns `VSR_EINVAL` for a role
other than full or witness (checked after the first four `VSR_AGAIN`
causes), or for an ID already held with a different op, view or epoch.
Otherwise it records the candidate, peer and target role, sets
`adoption_status` to `VSR_IO_RETRY`, takes the application fence, and
picks the first stage:

| Checkpoint | Role | Path |
| --- | --- | --- |
| none | witness | finishes at once with `VSR_IO_OK` |
| none | full | genesis INSTALL |
| given | witness | RESTORE, then publish |
| given, not held locally | full | FETCH, SYNC, RESTORE, publish, INSTALL |
| given, held locally, not the next row | full | SYNC if not yet synced, RESTORE, publish, INSTALL |
| given, held locally, synced and published, the role unchanged | full | INSTALL |

The last row is a recovery that goes back to the checkpoint the replica started
from or restored before: the offer has that one, an older one or none, or a newer
one whose closing entry the replica's log holds
([transfer.md](transfer.md) "State transfer"). The store's base is that checkpoint already, so a RESTORE
would only drop the client records above it, which the replay would then store
again ([decisions/replay-keeps-stored-results](../decisions/replay-keeps-stored-results.md)).
The application goes back to the image and replays from there.

FETCH names the peer, the candidate as target and the published
checkpoint, if any, as basis, passes their leases, and reserves
`manifest_bytes` for the completion. Its success checks that the returned
descriptor has the candidate's ID, op, view and epoch, and retains it in
the candidate slot as `local` and not `durable`.

On a witness the RESTORE follows whether or not the slot holds a local
image; no FETCH or SYNC runs.

The RESTORE STORE carries `VSR_STORE_RESTORE_CHECKPOINT` and a hard state
built by `vsr_protocol_hard`, with the target role and
`committed = max(stable_commit, checkpoint.op)`, passed through
`vsr_transition_hard`. Its log end is at least `checkpoint.op + 1`. When the
STORE is emitted, the module raises `written_end`,
`log_end` and `desired_commit` to match, and sets `hard_sequence` to the
STORE's sequence. When it is safe, publication also
drops cached entries at or below the checkpoint's op, forgets a
`proposed_boundary` there (that RECONFIGURE was discarded, because a member
that applies a committed one has left the epoch), moves `log_begin` to
`op + 1`, tells replication that history changed, and makes the restored
client base current (`clients_stored`, `clients_sequence`). A witness then
takes the witness role with `applied = 0` and finishes; a full replica goes
on to INSTALL.

The target role reaches the status only there, or when INSTALL completes. No
other hard state is built meanwhile that could say the old one:

- It differs from the status only when a witness is promoted, in a transfer or a
  recovery of a `TRANSFERRING` epoch. Such a replica takes no PREPARE or COMMIT
  and no call for a view, and it installs the epoch only after the transfer.
- The fence of that epoch waits for the application, which the adoption holds.
- A later epoch isn't entered directly: its boundary lies past the RESTORE's
  commitment.

The epoch's own `STEADY` record, which settles a role, excludes an adoption
([epochs.md](epochs.md) "Reaching `STEADY`").

INSTALL names the candidate's op, descriptor and lease and the publication
sequence (`safe_sequence` when nothing had to be published), or op 0 and no
descriptor at genesis. `install_poll` waits while
another owner holds the application fence, and takes the fence when it
emits. Its completion, always successful (see Edges), sets `applied` to the
op and `applied_view` to the checkpoint's view (0 at genesis), raises the
client base (`clients_stored`, `clients_sequence`) to a checkpoint's op
and the publication sequence when it was lower, sets `replay` to whether
`stable_commit` lies past the op, sets the target role and finishes with
`VSR_IO_OK`. Replay of the suffix belongs to the shared APPLY path.

Every job ends the same way, a capture and a witness's anchor publication
included: it clears the candidate, the publication sequence and the fence,
and leaves `adoption_status` at the status the job ended with:
`VSR_IO_OK`, `VSR_IO_CANCELLED`, or an adoption's failed FETCH's or SYNC's
status. A capture always ends with `VSR_IO_OK`, also when it failed or
`capture_poll` abandoned it: a start or a transfer may wait for one, and must not
take its failure for that of an adoption. The
transition engine reads the status once `vsr_checkpoint_busy` turns false.

**Foreign base.** `vsr_checkpoint_restore_base` runs the adoption machinery
for a selected later number. It always issues a RESTORE, even for the same
published image or the empty base. It waits for the issued log to be settled
and for log loads and old transactions to drain. The HARD_STATE commits only
the base and marks any retained suffix partial. If the old log starts beyond
`base + 1`, the RESTORE discards it and publication clears the old log cache.
`vsr_checkpoint_issued` preserves the RESTORE's target role while that record
is pending. A full replica installs the chosen image or genesis; a witness
publishes the anchor or empty base without fetching an image. Replication
stages these frontiers behind the old public history tuple (see
[restart.md](restart.md) “Joining a later number”).

### Cancellation

`vsr_checkpoint_cancel_adoption` acts only on an adoption; a capture, a
recovery INSTALL and a witness's anchor publication ignore it:

- FETCH, SYNC or STORE not yet emitted, or an INSTALL not yet emitted that
  no RESTORE came before: the adoption ends now with `VSR_IO_CANCELLED`.
- FETCH or SYNC outstanding: it is marked, and ends at that completion,
  with `VSR_IO_CANCELLED`, or with the operation's status when it failed.
- Once a RESTORE STORE is emitted, the STORE, publication and INSTALL
  run to the end, so the store base and the application stay consistent;
  an INSTALL already emitted also runs to the end. `busy` stays
  true until then.

A cancelled adoption releases the candidate slot only when it is a
descriptor-only slot that is neither published nor pinned. A fetched
image stays in its slot for the DROP step.

### Recovery

At boot the transition engine passes the recovered checkpoint to
`vsr_checkpoint_recover`, which fails when the module is busy, no
checkpoint is given, or no slot is free or its lease cannot be retained;
the transition engine then fences with `VSR_FAILURE_INVARIANT`. The
checkpoint goes straight into a published slot, `durable`, and sets
`checkpoint_op`. On a full replica the slot is `local`, an advertisement
round is due, `adoption_status` becomes `VSR_IO_RETRY`, and the module
queues INSTALL with the current `safe_sequence` as its publication
sequence unless the recovered view is of a later number than the last normal
view. The core leaves that anchor available for comparison with a new offer
instead of installing it on boot. A boot INSTALL is not an adoption and
cannot be cancelled. On any other role the slot is a remote anchor (not `local`) and nothing is queued. A
boot without a recovered checkpoint reaches one later through
`vsr_checkpoint_adopt`: with none (genesis INSTALL) when the transition
engine restores locally, or with the one a recovery transfer selects.

### TRIM

When idle and not loading the log, the TRIM step stores a
`VSR_STORE_TRIM` from `published.op + 1` once that is beyond `log_begin`.
A full replica needs nothing more; a witness also needs invariant 6's
coverage of the retained entries it would remove (none when it retains
none). The STORE carries no lease and `written_end` as its log end. When
the TRIM's revision is safe, the step releases cached entries below the
new start and moves `log_begin`. The step runs only while idle: when a
capture starts before the TRIM is safe, `log_begin` moves only after the
capture's job ends, and `vsr_checkpoint_revision_ready` is false from the
TRIM's safety until then. While a TRIM is pending, adoption returns
`VSR_AGAIN`.

### DROP

The DROP step takes the first slot that is used, not the candidate, not pinned
and not being dropped. A slot whose image is not `lost` must also not be
published (except a demoted anchor, invariant 9), and waits while the epoch
guard is set. A lost image doesn't: it serves no donor and backs no anchor,
even in the published slot of a promoted witness that fetched it, and the
adoption that ends the handoff, and so clears the guard, may be waiting for
the DROP. A descriptor-only slot is released at once. A local image gets a
DROP with the slot's lease and is marked `dropping`. The task's sequence is
`safe_sequence`: from that revision on the store doesn't need the image, and
the host deletes it only once the revision is on media
(decisions/checkpoint-media-order). In replicated mode the DROP may therefore
stay out for a flush interval; its slot is taken until then, and nothing else
waits for it but an adoption of the same ID. On success the slot is released;
a published one stays, as a remote anchor, with `local`, `durable` and `lost`
cleared. On failure the mark is cleared and a retry is scheduled.

### Advertisement and coverage

A normal full replica whose published slot is `local` sends a
`VSR_MSG_CHECKPOINT` (its cluster, `status.epoch`, `status.view` and
replica ID; number: the op; body: the descriptor, with the slot's lease)
to each other member of the current configuration, witnesses included,
one SEND per poll. A publication of a `local` slot or a full replica's
recovery starts a round at once; after a round the next is due
`heartbeat_ns` later. With no round due and no deadline set, the step
sets the deadline `heartbeat_ns` ahead. A failed SEND sets the next
round's deadline to `retry_ns` after the failure; a round still in
progress overwrites it with `heartbeat_ns` when it ends.
`vsr_checkpoint_deadline` reports only what the poll would act on
(decisions/deadline-means-work): the retry deadline while a retry is
pending, and otherwise the advertisement deadline while the module is idle,
no round is in progress, and the replica is normal and full with a `local`
published slot and an installed history for its view's number.

A received advertisement counts only when its epoch and restart number match
and the replica is not awaiting a later history, its cluster matches, and
its sender is a full member of the current
configuration; a lower op than that member's recorded coverage is
ignored. Every role records coverage; only a witness reads it. A witness
also retains the descriptor as its remote anchor when its op is beyond
`checkpoint_op` and below any anchor it holds, and when the payload fits
beside the maintenance baseline, crediting the lease of the anchor it
would replace when nothing else references it. A lease that cannot be
retained returns `VSR_AGAIN`, leaving the input unconsumed and the
coverage unchanged. Any other event the module is given is ignored.

When idle, a witness publishes the remote anchor under invariant 8: it
moves it into a free slot and publishes it through the
`STORE_PENDING`/`STORE_ACTIVE` path with a PUBLISH, not a RESTORE, and
without the application fence. With no free slot it waits.

An anchor can be retained before or while another job stores a checkpoint
at or beyond it: a RESTORE, or the PUBLISH of the same checkpoint,
advertised again. When that STORE is safe and `checkpoint_op` moves,
publication releases the held anchor, so a later advertisement can be
retained.

### Capacity

`maintenance_capacity` is the capture baseline. It needs six free,
unreserved leases (three transient transfer leases and the ordinary
three-slot reserve), seven with a new completion, and payload bytes for a
new completion's manifest, two commands, a result, a manifest and a
message.
`capture_capacity` is what a capture asks: the baseline, or, when it is due for
lack of room, two leases and `progress_bytes`, which no input takes
([overview.md](overview.md)).
A witness's remote anchor uses the same test without the new completion.

`maintenance_evict` releases one cached log entry (the first in cache
order) that is applied, whose commit has been announced
(`notified_commit`), that is stored at or below `stored_sequence`, and
whose lease nothing else references. It acts only when releasing every
such entry would satisfy `capture_capacity`; otherwise it releases nothing. It
does not move `log_begin`: the entry stays in the store.

### Stop

`vsr_checkpoint_stop` marks the module stopped, releases the fence, the
remote anchor and every slot's lease, and clears `published`, the
candidate and both deadlines. It emits no DROP, and leaves `stage`, a
pending TRIM and `adoption_status` as they were. Completions that arrive
later are ignored.

## Edges

- **Overview and the extension allocator** ([overview.md](overview.md)).
  `src/extension.c` sizes and places the module's block, routes CHECKPOINT
  events and `VSR_MSG_CHECKPOINT` messages to it after the epoch and
  transition modules have declined them (no message reaches it while the
  replica is STARTING), polls it after them and before reads, dispatches
  completions by tag range, takes the minimum of its deadline with the others,
  stops it last, and feeds `vsr_checkpoint_min_sequence` into the replication
  engine's RECLAIM floor. `src/core.c` fences a SNAPSHOT_SYNC that is neither
  OK nor RETRY (`VSR_FAILURE_SNAPSHOT`), a non-OK INSTALL
  (`VSR_FAILURE_APPLICATION`), and a `VSR_IO_CORRUPT` from any snapshot
  operation (`VSR_FAILURE_SNAPSHOT`), before the module sees the completion;
  so the module only sees successful INSTALL, SYNC that is OK or RETRY, and
  non-corrupt failures of CAPTURE, FETCH, DROP and SEND. Once STOP quiesces
  the core, no event or completion reaches the module. `src/validate.c` checks
  a CAPTURE or FETCH result against its task before admission; the module
  repeats that match and fences with `VSR_FAILURE_SNAPSHOT` if it fails.
- **Replication** ([replication.md](replication.md)). The module issues
  every operation through `vsr_protocol_emit` and `vsr_protocol_store`,
  and reads and writes the protocol state that describes the log:
  `log_begin`, `written_end`, `log_end`, `safe_sequence`,
  `stable_commit`, `proposed_boundary`, the client base,
  `checkpoint_requested`, and the log cache, whose entries it releases on eviction, TRIM and RESTORE.
  Pending results and the application fence hold capture and adoption
  back.
- **Transition** ([transition.md](transition.md)). The transition engine
  is the only caller of `vsr_checkpoint_adopt`, `_cancel_adoption`,
  `_busy`, `_adoption_status` and `_recover`. It decides whether a
  checkpoint is adopted at all, validates the suffix first, adopts the
  module's own published anchor (itself as peer) on a full replica when
  that is newer than the selection and within its committed floor, and
  starts its fetch cursor after the published op once the module is idle.
  Its log
  offers copy the published checkpoint, pin it on a full replica and unpin
  it when the offer is released; `vsr_checkpoint_revision_ready` gates new
  offers. The module calls `vsr_transition_hard` to shape a RESTORE's hard
  state and `vsr_transition_busy`, or `vsr_transition_installing` when short, to
  hold remote-anchor publication, and asks `vsr_transition_capture_allowed`
  before a capture for lack of room or for a full member that asked, which the
  transition engine reports with `vsr_checkpoint_ask`. It asks
  `vsr_checkpoint_relief` whether to wait for the former, and
  `vsr_checkpoint_settled` before a promoted witness compares an offer with its log:
  no job runs and no TRIM is out. The
  transition engine passes `VSR_MSG_CHECKPOINT` through whatever view it
  carries, so advertisements reach the module during view change and
  recovery. `src/protocol.c` sets `checkpoint_requested` for a CHECKPOINT
  event only when the extensions leave it unhandled, which this module
  never does.
- **Epochs** ([epochs.md](epochs.md)). The epoch module sets the guard with
  `vsr_checkpoint_guard` while a donor obligation is outstanding and clears it
  at handoff; the guard stops every DROP but a lost image's, and a witness's
  TRIM and anchor publication. It asks `vsr_checkpoint_adopting` before it
  records `STEADY`. The epoch boundary holds capture back until
  applied, and a new `current.epoch` resets coverage.
- **Reads** ([reads.md](reads.md)). A read fence holds
  `application_busy`; capture waits for it, and INSTALL waits for any fence
  the module does not own.

## Failure handling

- **CAPTURE** that fails without corruption releases its slot, returns the
  module to idle, sets `checkpoint_requested` again and schedules a retry
  after `retry_ns`; no other checkpoint work but DROPs runs until then.
- **SNAPSHOT_SYNC** that ends RETRY marks the slot `lost` and ends the job as
  a failed CAPTURE or FETCH does: a capture is retried after `retry_ns`, and
  an adoption finishes with the failure as `adoption_status`, after which the
  transition engine waits the same time. The image gets one DROP, also when the
  adoption was cancelled meanwhile.
- Both, and each publication, are reported to the protocol module
  (`vsr_protocol_checkpoint_failed`, `vsr_protocol_checkpoint_published`),
  which counts `VSR_WAITING_ROOM` from them ([replication.md](replication.md)
  "Waiting").
- **FETCH** that fails without corruption releases a descriptor-only
  candidate that is not published, and finishes the adoption with the
  failure as `adoption_status`; the transition engine restarts selection
  after `retry_ns`.
- **DROP** that fails without corruption leaves the slot in place and
  schedules a retry after `retry_ns`; no checkpoint work runs until then.
- **SEND** of an advertisement that fails sets the next round's deadline
  to `retry_ns` later, unless a round still in progress replaces it when
  it ends.
- **Mismatched results.** A CAPTURE or FETCH result with no descriptor, or
  one that does not match the task, and a CAPTURE whose ID another slot
  holds, fence the instance with `VSR_FAILURE_SNAPSHOT`.
- **Refused emits.** A CAPTURE, FETCH, SYNC, STORE, INSTALL, DROP or SEND
  that `vsr_protocol_emit` or `vsr_protocol_store` refuses leaves the
  stage as it was; a later poll tries again.
- **Refused pins.** `vsr_checkpoint_pin` returns false for an unknown ID, a
  slot being dropped, or a pin count at `UINT32_MAX`; the transition
  engine then releases the offer it was building.
- **Internal inconsistency** fences with `VSR_FAILURE_INVARIANT`: an
  unknown stage, an unpin of an unknown or unpinned slot, a DROP
  completion for an unknown ID, a CAPTURE, FETCH or SYNC completion with
  no candidate, a completion with an unknown tag, or a failed lease retain
  on a successful CAPTURE or FETCH.
- **Store failures** of PUBLISH, RESTORE and TRIM fence storage in the
  core; STORE completions belong to the replication engine, and the
  module never sees them.

## Tests

- `tests/integration/checkpoints.c`: capture, trim and restart in durable,
  replicated and minimum-budget modes; a recovered anchor at the log tip;
  capture retry and STOP with a CAPTURE outstanding. In both durability
  modes: a delayed snapshot that must not rewind, with requests answered
  while its SNAPSHOT_SYNC is outstanding and no PUBLISH before that
  completes; a SNAPSHOT_SYNC that fails; a SNAPSHOT_SYNC that ends RETRY, of
  a capture (three in a row, with a DROP that fails, and while stopping) and
  of a fetched snapshot (on a recovering and a lagging member, with a DROP
  that fails, after the adoption was cancelled, and on a witness promoted
  over its own anchor); the revision a DROP names, first
  issued, retried, and for a demoted anchor; a demoted member promoted
  again; distinct full-member coverage before a witness publishes and trims;
  a recovery FETCH with duplicated messages, synced before its RESTORE and
  not again after a crash.
- `tests/integration/capture.c`: hints deferred by APPLY, read and replay
  fences, coalesced, interval and genesis capture, witnesses ignoring
  hints, CAPTURE retry and corruption, inconsistent CAPTURE results,
  manifests at their limits, capture across an epoch boundary, deferral
  under capacity pressure, and advertisements that go on while a capture is
  deferred.
- `tests/integration/full_log.c`: checkpoints that a full log asks for: one in
  normal work, at most two in a short period, none with nothing applied or once
  room is back; at the minimum budgets with requests waiting; a failed one at a
  start; a short witness's remote anchor between two rounds. Groups on logs of
  twenty entries through hundreds of requests and 60 restarts.
- `tests/integration/snapshots.c`: the joint snapshot operations end to end
  with real engines on both sides of a FETCH.
- `tests/integration/failures.c`: DROP retry, and FETCH unavailability
  leading to rediscovery.
- `tests/integration/lifecycle.c`: STOP with each snapshot operation
  outstanding.
- Regression tests on anchors and transfer:
  `tests/regression/anchor_behind_applied.c`,
  `tests/regression/recovery_coverage.c`,
  `tests/regression/transfer_anchor.c`, `tests/regression/trim_resend.c`,
  `tests/regression/witness_prefix.c`,
  `tests/regression/witness_stale_anchor.c`,
  `tests/regression/promoted_witness.c`,
  `tests/regression/reply_restore.c`,
  `tests/regression/restore_client_load.c`,
  `tests/regression/restart_without_refill.c` and
  `tests/regression/hard_state_continues.c` (`steady_and_restore`). Each header says what it pins.

## Known limits

- A witness can neither take a checkpoint nor ask for one, so its full log waits
  for `f + 1` full members
  ([open/store-short-witness-waits](../open/store-short-witness-waits.md)).
- A pending retry after a failed CAPTURE or DROP, or a lost capture, pauses
  all checkpoint work but DROPs, adoption steps included, for up to
  `retry_ns`. After a failed DROP it pauses DROPs too.
- Capture and adoption need a free slot among the `transfers + 4`. When
  none is free, a hint waits and an adoption returns `VSR_AGAIN`.
