# Checkpoints

Covers: `src/checkpoint.c`, `src/checkpoint.h`
Contract: `include/vsr.h`; DESIGN.md "Storage and application state", "Membership and state availability"; docs/protocol.md "Checkpoints and immutable offers"; docs/vsr-api.md "Log and checkpoint transfer", "Application operations and failures"
Tests: `tests/integration/checkpoints.c`, `tests/integration/capture.c`, `tests/integration/snapshots.c`, `tests/integration/failures.c`, `tests/integration/lifecycle.c`, `tests/regression/anchor_behind_applied.c`, `tests/regression/recovery_coverage.c`, `tests/regression/transfer_anchor.c`, `tests/regression/trim_resend.c`, `tests/regression/witness_prefix.c`, `tests/regression/reply_restore.c`

## Purpose

The checkpoint module is the core's owner of snapshot images and of the
replica's published recovery anchor. It:

- captures a local checkpoint when a hint or `checkpoint_interval` asks for
  one on a full replica;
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
   when it is not.
2. **One slot per snapshot ID.** A slot holds one checkpoint descriptor and
   one retained lease on its payload graph. Adoption reuses the slot that
   already holds the ID, so repeated FETCHes of one ID share one local
   hold and one eventual DROP. A CAPTURE that returns an ID another slot
   holds fences the instance with `VSR_FAILURE_SNAPSHOT`.
3. **No FETCH or pin across a DROP.** While a slot's DROP is in flight,
   `vsr_checkpoint_pin` refuses it and `vsr_checkpoint_adopt` returns
   `VSR_AGAIN` for its ID.
4. **What is in use is kept.** DROP never targets the candidate slot, a
   pinned slot, or any slot while the epoch guard is set. It targets the
   published slot only for a demoted anchor (invariant 9).
5. **Publication follows a safe store revision.** `published` and
   `status.checkpoint_op` move only when `safe_sequence` reaches the
   sequence of the STORE that published or restored the checkpoint; only
   recovery publishes at once, a checkpoint the store already holds. In
   durable mode a fresh image is SNAPSHOT_SYNCed before that STORE is
   issued.
6. **Trimming follows publication.** TRIM removes only entries at or below
   the published checkpoint's op, and `log_begin` moves only once the TRIM's
   revision is safe. A witness also needs the guard clear and the retained
   prefix covered by `f + 1` full members' advertisements.
7. **Coverage is per epoch and monotone.** Coverage is kept per member of
   the current configuration and counts only advertisements from full
   members of the current epoch. Within an epoch a member's coverage only
   grows; a change of `current.epoch` resets it and releases any retained
   remote anchor.
8. **A witness holds at most one remote anchor and publishes it only when
   safe.** It retains the smallest advertised checkpoint beyond its own
   `checkpoint_op`, and publishes it only when it is committed, covered by
   `f + 1` full members, the guard is clear and no transition is busy
   (decisions/witness-remote-anchor-publication).
9. **A witness drops a local image only when it is covered.** A published
   slot that still holds a local image on a witness (such as a demoted
   full member's donor image) is dropped once `f + 1` full members cover its op
   and the guard is clear; the slot stays published as a remote anchor.
10. **A witness RESTORE waits for no promises**
    (decisions/witness-restore-without-promises).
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
    pending or outstanding.
14. **Capture runs only on eligible progress.** CAPTURE is issued only on a
    normal full replica whose applied position has reached the current
    epoch boundary, with the application fence free, no pending results,
    client records stored through `applied`, and the capture baseline available
    (decisions/capture-deferral-under-pressure).
15. **Stopped means empty.** After `vsr_checkpoint_stop` the module holds
    no slot, lease, remote anchor or fence, polls nothing, sets no
    deadline and ignores completions.

## How it works

### State and memory

`vsr_checkpoint_size` and `vsr_checkpoint_init` lay out one block from the
extension allocator: `struct vsr_checkpoint_state`, then `transfers + 4`
slots, then one coverage entry per configured member (`limits.members`).
Each part is aligned to `cache_line_bytes` (64 when zero, never less than
`max_align_t`). `VSR_ELIMIT` reports a layout that overflows.

A slot (`struct checkpoint_slot`) holds:

- the descriptor and its retained lease;
- `pins`, the count of log offers that pinned it;
- `local`: the adapter holds a local image for it (CAPTURE, FETCH or a
  recovered full replica's image), so it must be dropped with DROP;
- `durable`: that image has been SNAPSHOT_SYNCed;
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

1. It resets coverage if `current.epoch` changed.
2. While a retry is pending (after a failed CAPTURE or DROP), it does
   nothing until `retry_at` passes. A retry scheduled before the core had
   time gets its `retry_at`, `now + retry_ns`, at the first poll with time.
3. A non-idle stage runs its step from the table above and the poll ends.
4. When idle, it tries in turn: the TRIM step, one DROP, a witness's
   remote-anchor publication, the capture trigger, and the advertisement
   step. The first that does work ends the poll; so does the capture
   trigger when it lacks the capture baseline.

### Capture

The trigger fires on a normal full replica with the application fence
free, no pending results and client records stored through `applied`, when
`checkpoint_requested` is set (by a CHECKPOINT event; witnesses ignore the
event) or `applied` is `checkpoint_interval` past `checkpoint_op`. If the
published checkpoint already sits at `applied`, the request is cleared.
Otherwise:

- without the capture baseline, the poll tries one cache eviction and ends
  (see "Capacity" below);
- without a free slot, nothing starts and the hint stays set;
- otherwise a free slot becomes the candidate and the stage becomes
  `CAPTURE_PENDING`.

`capture_poll` checks again. If the replica is no longer normal and full,
or `applied` is below the epoch boundary, the slot is released and the
module returns to idle, leaving `checkpoint_requested` as it was. While the application
fence is held, results are pending or client records lag `applied`, it
waits. If the baseline is gone it evicts
one cache entry, or releases the slot and returns to idle. Otherwise it
emits CAPTURE with a template (op `applied`, view `applied_view`, the
current epoch descriptor, zero ID and an empty manifest) and the store
sequence `stored_sequence`, reserving `manifest_bytes` for the completion.
It takes the application fence and clears `checkpoint_requested`.

On success the module checks that the returned descriptor matches the
template and that its ID is not held by another slot, releases the fence,
retains the descriptor in the candidate slot as `local`, and moves to
`SYNC_PENDING` in durable mode or `STORE_PENDING` otherwise. The STORE is a
`VSR_STORE_PUBLISH_CHECKPOINT` carrying the slot's lease, with `written_end`
as the log end. Once safe, the slot becomes `published`, `checkpoint_op`
moves, an advertisement round starts and the module returns to idle. The
slot published before stays used; the DROP step releases it.

### Adoption

The transition engine calls `vsr_checkpoint_adopt` once it has chosen a
checkpoint, after it has validated the selected suffix (see
[transition.md](transition.md)). The call returns `VSR_AGAIN`, retaining
nothing, while the module is busy, the application fence or results are
pending, a TRIM is pending, the ID's slot is being dropped, or no slot is
free. It returns `VSR_EINVAL` for a role other than full or witness, or for
an ID already held with a different op, view or epoch. Otherwise it records
the candidate, peer and target role, sets `adoption_status` to
`VSR_IO_RETRY`, takes the application fence, and picks the first stage:

| Checkpoint | Role | Path |
| --- | --- | --- |
| none | witness | finishes at once with `VSR_IO_OK` |
| none | full | genesis INSTALL |
| given | witness | RESTORE, then publish |
| given, not held locally | full | FETCH, SYNC (durable mode), RESTORE, publish, INSTALL |
| given, held locally | full | SYNC if durable mode and not yet synced, RESTORE, publish, INSTALL |

FETCH names the peer, the candidate as target and the published
checkpoint, if any, as basis, passes their leases, and reserves `manifest_bytes` for the
completion. Its success retains the returned descriptor in the candidate
slot as `local`.

The RESTORE STORE carries `VSR_STORE_RESTORE_CHECKPOINT` and a hard state
built by `vsr_protocol_hard`, with the target role and
`committed = max(stable_commit, checkpoint.op)`, passed through
`vsr_transition_hard`. Its log end is at least `checkpoint.op + 1`. When the
STORE is emitted, the module raises `written_end`,
`log_end` and `desired_commit` to match, and sets `hard_sequence` to the
STORE's sequence. When it is safe, publication also
drops cached entries at or below the checkpoint's op, moves `log_begin` to
`op + 1`, tells replication that history changed, and makes the restored
client base current (`clients_stored`, `clients_sequence`). A witness then
takes the witness role with `applied = 0` and finishes; a full replica goes
on to INSTALL.

INSTALL names the candidate's op, descriptor and lease and the publication
sequence, or op 0 and no descriptor at genesis. `install_poll` waits while
another owner holds the application fence. Its completion sets `applied`
and `applied_view`, raises the client base to a checkpoint's op when it
was lower, sets `replay` to whether committed entries lie past the op,
sets the target role
and finishes with `VSR_IO_OK`. Replay of the suffix belongs to the shared
APPLY path.

A finished job clears the candidate, the publication sequence and the
fence, and leaves `adoption_status` at the status the job ended with:
`VSR_IO_OK`, `VSR_IO_CANCELLED`, or a failed CAPTURE's or FETCH's status. The
transition engine reads it once `vsr_checkpoint_busy` turns false.

### Cancellation

`vsr_checkpoint_cancel_adoption` acts only on an adoption:

- FETCH, SYNC or STORE not yet emitted, or a genesis INSTALL not yet
  emitted: the adoption ends now with `VSR_IO_CANCELLED`.
- FETCH or SYNC outstanding: it is marked, and ends at that completion.
- Once a RESTORE STORE is emitted, the STORE, publication and INSTALL
  run to the end, so the store base and the application stay consistent;
  a genesis INSTALL already emitted also runs to the end. `busy` stays
  true until then.

Ending an adoption releases the candidate slot only when it is a
descriptor-only slot that is neither published nor pinned. A fetched
image stays in its slot for the DROP step.

### Recovery

At boot the transition engine passes the recovered checkpoint to
`vsr_checkpoint_recover`, which fails when the module is busy or no slot
can be retained. The checkpoint goes straight into a published slot and
sets `checkpoint_op`. On a full replica the slot is `local` and `durable`,
an advertisement round is due, and the module queues INSTALL with the
current `safe_sequence` as its publication sequence; this is not an
adoption and cannot be cancelled. On a witness the slot is a remote anchor
and nothing is queued. A boot without a recovered checkpoint reaches
genesis through `vsr_checkpoint_adopt` with no checkpoint.

### TRIM

When idle and not loading the log, the TRIM step stores a
`VSR_STORE_TRIM` from `published.op + 1` once that is beyond `log_begin`.
A full replica needs nothing more; a witness also needs invariant 6's
coverage of the retained entries it would remove (none when it retains
none). When the TRIM's revision is safe, the step releases cached entries
below the new start and moves `log_begin`. While a TRIM is pending,
adoption returns `VSR_AGAIN`.

### DROP

The DROP step skips the whole pass while the epoch guard is set. Otherwise
it takes the first slot that is used, not the candidate, not pinned, not
being dropped, and not published (except a demoted anchor, invariant 9). A
descriptor-only slot is released at once. A local image gets a DROP with
the slot's lease and is marked `dropping`. On success the slot is
released; for the demoted anchor it stays published with `local` and
`durable` cleared. On failure the mark is cleared and a retry is scheduled.

### Advertisement and coverage

A normal full replica whose published slot is `local` sends a
`VSR_MSG_CHECKPOINT` (number: the op; body: the descriptor, with the
slot's lease)
to each other member of the current configuration, one SEND per poll. A
publication or recovery starts a round at once; after a round the next is
due `heartbeat_ns` later. A failed SEND reschedules the next round for
`retry_ns` after the failure. `vsr_checkpoint_deadline` reports the retry deadline
and, while idle, normal and full, the advertisement deadline.

A received advertisement counts only when its epoch is the current epoch,
its cluster matches and its sender is a full member of the current
configuration; a lower op than that member's recorded coverage is
ignored. A witness also retains the descriptor as its remote anchor when
its op is beyond `checkpoint_op` and below any anchor it holds, and when
the payload fits beside the maintenance baseline, counting the lease of
the anchor it would replace. A lease that cannot be retained returns
`VSR_AGAIN`, leaving the input unconsumed.

When idle, a witness publishes the remote anchor under invariant 8: it
moves it into a free slot and publishes it through the
`STORE_PENDING`/`STORE_ACTIVE` path with a PUBLISH, not a RESTORE, and
without the application fence.

### Capacity

`maintenance_capacity` is the capture baseline. It needs six free,
unreserved leases (three transient transfer leases and the ordinary
three-slot reserve), seven with a new completion, and payload bytes for a
new completion's manifest, two commands, a result, a manifest and a
message.
A witness's remote anchor uses the same test without the new completion.

`maintenance_evict` releases one cached log entry that is applied, whose
commit has been announced, and that is stored at or below
`stored_sequence`, and whose lease nothing else references.
It acts only when releasing every such entry would restore the baseline;
otherwise it releases nothing.

### Stop

`vsr_checkpoint_stop` marks the module stopped, releases the fence, the
remote anchor and every slot, and clears both deadlines. Completions that
arrive later are ignored.

## Edges

- **Overview and the extension allocator** ([overview.md](overview.md)).
  `src/extension.c` sizes and places the module's block, routes
  CHECKPOINT events and `VSR_MSG_CHECKPOINT` messages to it after the
  epoch and transition modules have declined them, polls it after them and
  before reads, dispatches completions by tag range, takes the minimum of
  its deadline with the others, stops it last, and feeds
  `vsr_checkpoint_min_sequence` into the replication engine's RECLAIM
  floor. `src/core.c` fences a non-OK SNAPSHOT_SYNC or INSTALL, and a
  `VSR_IO_CORRUPT` from any snapshot operation, before the module sees the
  completion; so the module only sees successful SYNC and INSTALL, and
  non-corrupt failures of CAPTURE, FETCH, DROP and SEND. `src/validate.c`
  checks a CAPTURE or FETCH result against its task before admission; the
  module repeats that match and fences with `VSR_FAILURE_SNAPSHOT` if it
  fails.
- **Replication** ([replication.md](replication.md)). The module issues
  every operation through `vsr_protocol_emit` and `vsr_protocol_store`,
  and reads and writes the protocol state that describes the log:
  `log_begin`, `written_end`, `log_end`, `safe_sequence`,
  `stable_commit`, the client base, `checkpoint_requested`, and the log
  cache, whose entries it releases on eviction, TRIM and RESTORE.
  Pending results and the application fence hold capture and adoption
  back.
- **Transition** ([transition.md](transition.md)). The transition engine
  is the only caller of `vsr_checkpoint_adopt`, `_cancel_adoption`,
  `_busy`, `_adoption_status` and `_recover`. It decides whether a
  checkpoint is adopted at all, validates the suffix first, and starts its
  fetch cursor after the published op once the module is idle. Its log
  offers copy the published checkpoint, pin it on a full replica and unpin
  it when the offer is released; `vsr_checkpoint_revision_ready` gates new
  offers. The module calls `vsr_transition_hard` to shape a RESTORE's hard
  state and `vsr_transition_busy` to hold remote-anchor publication. The
  transition engine passes `VSR_MSG_CHECKPOINT` through whatever view it
  carries, so advertisements reach the module during view change and
  recovery.
- **Epochs** ([epochs.md](epochs.md)). The epoch module sets the guard
  with `vsr_checkpoint_guard` while a donor obligation is outstanding and
  clears it at handoff; the guard stops every DROP and a witness's TRIM and
  anchor publication. The epoch boundary holds capture back until applied,
  and a new `current.epoch` resets coverage.
- **Reads** ([reads.md](reads.md)). A read fence holds
  `application_busy`; capture waits for it, and INSTALL waits for any fence
  the module does not own.

## Failure handling

- **CAPTURE** that fails without corruption releases its slot, returns the
  module to idle, sets `checkpoint_requested` again and schedules a retry
  after `retry_ns`; no other checkpoint work runs until then.
- **FETCH** that fails without corruption releases a descriptor-only
  candidate that is not published, and finishes the adoption with the
  failure as `adoption_status`; the transition engine restarts selection.
- **DROP** that fails without corruption leaves the slot in place and
  schedules a retry after `retry_ns`.
- **SEND** of an advertisement that fails moves the next round to
  `retry_ns` later.
- **Mismatched results.** A CAPTURE or FETCH result with no descriptor, or
  one that does not match the task, and a CAPTURE whose ID another slot
  holds, fence the instance with `VSR_FAILURE_SNAPSHOT`.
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
  replicated and minimum-budget modes; a delayed snapshot that must not
  rewind; a recovered anchor at the log tip; distinct full-member coverage
  before a witness publishes and trims; capture retry and STOP with a
  CAPTURE outstanding; a recovery FETCH with duplicated messages.
- `tests/integration/capture.c`: hints deferred by APPLY, read and replay
  fences, coalesced, interval and genesis capture, witnesses ignoring
  hints, CAPTURE retry and corruption, inconsistent CAPTURE results,
  manifests at their limits, capture across an epoch boundary, and
  deferral under capacity pressure.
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
  `tests/regression/witness_prefix.c` and
  `tests/regression/reply_restore.c`. Each header says what it pins.

## Known limits

- While a capture hint is due but the capture baseline is unavailable and
  nothing can be evicted, the poll ends before the advertisement step, so
  the replica stops advertising (open/deferred-capture-stops-advertising).
- docs/vsr-api.md and a comment in `src/transition.c` say a RESTORE counts
  retention promises; the module's RESTORE counts none
  (open/witness-restore-coverage-wording).
- A pending retry after a failed CAPTURE or DROP pauses all checkpoint
  work, adoption steps included, for up to `retry_ns`.
- Capture and adoption need a free slot among the `transfers + 4`. When
  none is free, a hint waits and an adoption returns `VSR_AGAIN`.
