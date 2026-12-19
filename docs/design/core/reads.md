# Reads

Covers: `src/reads.c`, `src/reads.h`
Contract: `include/vsr.h`; docs/design/model.md "Client and read semantics"; docs/protocol.md "Read barriers"; docs/vsr-api.md "Requests, replies, and reads"
Tests: `tests/unit/reads.c`, `tests/integration/reads.c`, `tests/integration/failures.c`, `tests/integration/capture.c`, `tests/integration/lifecycle.c`, `tests/regression/stuck_backup_messages.c`, `tests/regression/limit_from_deposed_primary.c`, `tests/fuzzy/scenario.c`

## Purpose

The reads module serves unlogged read barriers. It admits a `READ` event
into a fixed slot, decides when the replica may grant it, and answers it
with exactly one output: a `READ_READY` fence or a `REPLY` that rejects it.
A linearizable read is granted on an established primary after a fresh
quorum round of `READ_PROBE` and `READ_ACK` messages. A causal read is
granted on any normal full member once its minimum is applied. For both kinds
of read, a nonzero minimum must name a position in the replica's history.
The module also answers the probes of its own primary when it is a backup.

What a barrier guarantees, which replies a client sees and what the adapter
does with a fence are the public contract:
[model.md](../model.md) "Client and read semantics",
[protocol.md](../../protocol.md) "Read barriers",
[vsr-api.md](../../vsr-api.md) "Requests, replies, and reads", and
`READ_READY` in [vsr.h](../../../include/vsr.h). This doc says how
`src/reads.c` carries it out.

The module produces no read value and keeps no application state. It never
logs a read.

## Invariants

1. **One slot per read.** Every admitted read holds one slot until its
   output is emitted or completed. A cookie is held by at most one slot
   that is not free.
2. **Exactly one answer.** A slot leaves service through one `REPLY` (from
   `READ_REJECTED`) or one `READ_READY` (from `READ_FENCED`), never both.
   Stopping the protocol, at STOP or at a latched failure, is the only
   exception: it frees every slot without output.
3. **Established before probing.** A round starts only on a full normal
   primary that is ready for protocol work (`vsr_protocol_ready`). A read joins
   one only if the primary's stable commit has passed the last op it inherited
   at its NORMAL installation; a round for a LIMIT needs no such commit.
4. **Fresh rounds.** A round's nonce is drawn when the round starts. Only
   linearizable reads waiting at that moment join it. A read admitted later
   waits for a later round, with a new nonce.
5. **One round at a time.** At most one round is active. A new one starts
   only after the last one confirmed, emptied, or was invalidated.
6. **Exact acknowledgments.** An acknowledgment counts only on a primary
   that is ready for protocol work, while its round is active, when its
   cluster is the replica's and its epoch, view, floor and nonce equal the
   round's, and only once per member of the current membership. The round
   confirms at `count - faults` acknowledgments, the primary's own included.
7. **Fence prerequisites.** A fence is emitted only by a full normal member
   that is not transferring an epoch, while no other application fence is
   held, and with `applied` at least the read's `min_op` and its round's
   floor (zero for a causal read). For nonzero `min_op`, `restart` must
   equal the number of the last normal view, or be earlier with
   `restart >= origin` and `min_op <= survived`.
8. **Fences hold the application.** Emitting a fence sets the shared
   `application_busy` flag. Only that fence's completion clears it.
9. **Invalidation.** A change of epoch or view, leaving NORMAL, or a new
   NORMAL installation rejects every waiting, in-round and confirmed slot
   and ends the active round. A fenced slot is never invalidated.
10. **Deadlines end only unfenced reads.** A deadline rejects a waiting,
    in-round or confirmed read with `TIMEOUT`, only once time is set. It
    never touches a fenced read or a read already rejected.
11. **Backups answer only their primary.** A replica acknowledges a probe
    only from the primary of its own epoch and view, while it is ready for
    protocol work, and only when its stable log covers the floor.
12. **One establishing NOOP.** The module proposes at most one NOOP between
    two resets, and only while a linearizable read waits on an unestablished
    primary with no active round. The resets happen at each NORMAL
    installation and at each poll that sees a changed epoch or view or a
    state other than NORMAL.

## How it works

### State and memory

The module's arena is one region of the extension arena (`src/extension.c`
plans it after the transition and checkpoint modules). `vsr_reads_size`
lays it out as:

- `struct vsr_reads`, padded to the alignment, which holds the byte arrays
  `acknowledged` and `sent` inline, `VSR_MAX_MEMBERS` entries each;
- `pending_reads` slots;
- padding of the total to the alignment.

The alignment is `cache_line_bytes`, or 64 when that is zero, and at least
`alignof(max_align_t)`. The extension pads the region's offset to it, so the
slot array starts on a cache line. An overflow in that arithmetic is
`VSR_ELIMIT`. `vsr_reads_init` zeroes the
region, recomputes the same offsets, sets `retry_at` to `VSR_NO_DEADLINE`
and publishes the state as `extension->reads`.

A slot (`struct read_slot`) holds a copy of the barrier, the cookie (the
`READ` event's ID), the floor of the round that confirmed it, its state and
its rejection status. The barrier is copied, so the module holds no input
lease: the core releases the event's lease when the event returns.

The module state holds one round and the view it was established in:

| Field | Meaning |
| --- | --- |
| `epoch`, `view` | The epoch and view the module last recorded; a difference seen on a poll invalidates pending reads |
| `inherited_end` | `log_end - 1` at the latest NORMAL installation: the last inherited op |
| `established` | Set by `start_round` once the stable commit has passed `inherited_end` |
| `noop_op` | Nonzero once a NOOP was proposed for establishment; only its being nonzero is read |
| `started`, `confirmed` | Numbers of the last round started and of the last one confirmed, for the routes that wait for one |
| `active` | A round is in progress |
| `nonce`, `floor` | The round's nonce and committed floor |
| `confirmations` | Distinct acknowledgments counted, the primary's own included |
| `acknowledged[i]`, `sent[i]` | Per member index of the current membership: acknowledged; probe sent since the last retry |
| `retry_at` | When the active round resends to unacknowledged members |
| `cursor` | Where the next poll starts its scan of the slots |

### Slot states

| State | Meaning | Leaves for |
| --- | --- | --- |
| `READ_FREE` | Unused | `READ_WAITING` or `READ_REJECTED` at admission |
| `READ_WAITING` | Admitted; linearizable reads wait for a round, causal reads for a covered and applied minimum | `READ_ROUND`, `READ_FENCED` (causal), `READ_REJECTED` |
| `READ_ROUND` | Member of the active round | `READ_CONFIRMED`, `READ_REJECTED` |
| `READ_CONFIRMED` | Its round reached a quorum; waits for applied progress and the application | `READ_FENCED`, `READ_REJECTED` |
| `READ_REJECTED` | Has a rejection status; waits to emit its `REPLY` | `READ_FREE` once the `REPLY` is emitted |
| `READ_FENCED` | `READ_READY` is outstanding | `READ_FREE` at its completion |

STOP moves every slot, in any state, to `READ_FREE`.

### Admission

`vsr_reads_event` handles a `READ` event. The core has already validated it
(`src/validate.c`: a barrier of the right size, nonzero cookie, `min_op`
below `UINT64_MAX`, `restart` at most `VSR_MAX_RESTART`, a known consistency).
The module scans every slot:

- a slot that is not free with the same cookie makes the event
  `VSR_EINVAL`;
- with no free slot the event is `VSR_AGAIN`.

A duplicate is found even when no slot is free. Either way the event is not
consumed and nothing changes. Otherwise the
first free slot takes the read as `READ_WAITING`. If the replica is not a
full normal member, or the read is linearizable and the replica is not the
primary, the slot becomes `READ_REJECTED` at once. The status is
`NOT_PRIMARY` when the replica is NORMAL and `BUSY` otherwise. Only then
is the barrier's restart checked by `read_position`. For a nonzero `min_op`,
an earlier number not covered by the report in invariant 7 also moves the
read straight to `READ_REJECTED`, with `RESTARTED`. A later number remains
waiting as for an unapplied minimum. A zero `min_op` ignores `restart`.

"Full normal" (`full_normal`) means: NORMAL state, full role, an epoch phase
other than `VSR_EPOCH_TRANSFERRING`, and a full-role entry for this replica
in the current membership. "Primary" adds that the view's primary is this
replica.

A rejected read still holds its slot until its `REPLY` is emitted, so it
counts against `pending_reads`.

### Establishment

A new NORMAL installation inherits its entire current log, and a later
committed entry of the current view establishes the prerequisite for read
probes (the comment in `src/reads.h`; the contract requires it).
`vsr_reads_normal` therefore records `inherited_end = log_end - 1` at each
NORMAL installation and clears `established` and `noop_op`.

`start_round` acts only when no round is active, the replica is the primary
and ready for protocol work, and a linearizable read is `READ_WAITING` or a
client route waits for a round ("Rounds for a LIMIT"). For the read, if
the view is not established, it checks `stable_commit > inherited_end`: the
commit position this replica has made safe has passed the inherited log,
so an entry of the current view has committed, whether a client command
or a NOOP. If not, and no NOOP was proposed yet, it proposes one
through `vsr_protocol_noop` and records its op in `noop_op`. The proposal
is declined under the same conditions as a client request's (no room in
the log cache or, as the host reported it, in the store; a proposed epoch
boundary not yet committed; the primary waits for its disk or its quorum,
[replication.md](replication.md) "Standing aside"); a declined NOOP is tried
again on a later poll, and the read waits. Commit progress then drives the next
poll, which finds the view established. A round that a route waits for starts
meanwhile, without the read.

### Rounds

Once established, or for a route, `start_round`:

1. draws a fresh nonce (`vsr_protocol_nonce`); if that fails, no round
   starts;
2. sets the floor to the replica's committed position;
3. records the current epoch and view, sets `active`, and arms `retry_at`
   one `retry_ns` ahead (`VSR_NO_DEADLINE` before the first `TIME` event);
4. clears `acknowledged` and `sent`, then marks the primary's own entry in
   both and counts it as the first confirmation;
5. in an established view, moves every `READ_WAITING` linearizable slot to
   `READ_ROUND` and stamps it with the floor.

With `count - faults == 1` (one member, no faults) the round confirms at
once and sends nothing.

`poll_round` sends the probes, one per poll: a `READ_PROBE` to the first
member whose `sent` is zero, carrying the floor and the nonce, tagged with
that member's index. A failed emission leaves `sent` clear and the next
member is tried. Witnesses are probed like full members. When `retry_at`
passes, it copies `acknowledged` into `sent`, so the next polls probe again
exactly the members that have not answered, with the same nonce and floor,
and re-arms `retry_at`. Before the first `TIME` event no retry happens; a
round started then has no `retry_at`, and the first poll with time set
treats its retry as due. A failed
SEND completion is not acted on: the retry deadline covers it, like a lost
probe or a lost acknowledgment (decisions/read-probe-retry-deadline). When
no slot is in `READ_ROUND` any more (all timed out) and no route waits for the
round, it ends without confirming.

### Rounds for a LIMIT

A client route asks for a round before it answers LIMIT
([requests.md](requests.md) "Client routes"). It holds no read slot. The module
tells it which round to wait for, the next one to start, and whether that one has
confirmed. Such a round:

- starts under the same conditions as one for reads, but doesn't need the view
  established. Its floor grants no read, and what earlier views executed is in
  the log the primary inherited. So it proposes no NOOP, which a store without
  room couldn't take;
- carries along the linearizable reads waiting then only if the view is
  established;
- is needed while a route that asked for it waits, like one with a slot in
  `READ_ROUND`;
- ends unconfirmed with the round, at a change of view or epoch or on leaving
  NORMAL. The route is then decided again.

`vsr_reads_ask` gives the route the number of the next round, with the epoch and
view. `vsr_reads_round` says whether that round or a later one has confirmed, and
forgets it once the epoch or view has changed. `vsr_protocol_awaits`, in
`src/protocol.c`, tells the module whether a route still waits. The route's own
deadline is the protocol module's ([requests.md](requests.md) "Client routes").

### Answering a probe

A backup receiving a `READ_PROBE` drops it unless:

- its cluster, epoch and view equal the message's;
- `vsr_protocol_ready` holds: NORMAL, booted, a member, not transferring,
  and its hard state written and safe;
- the sender is the backup's primary and not the backup itself;
- the floor is below `stable_end`, so the backup's stable log covers it.

It then emits a `READ_ACK` to the primary, echoing the floor and nonce. If
that emission fails the probe is consumed and dropped: the primary probes
again at its `retry_at`
([decisions/messages-dropped-not-refused](../decisions/messages-dropped-not-refused.md)).
Witnesses acknowledge like full backups: the check needs no applied state.

On the primary, a `READ_ACK` counts under invariant 6. A duplicate, an
acknowledgment from a non-member, one with another nonce or floor, and one
arriving after the round confirmed are all dropped. When confirmations
reach `count - faults`, `confirm_round` moves every `READ_ROUND` slot to
`READ_CONFIRMED` and ends the round. The next waiting linearizable reads
start the next round on a later poll.

### Fences

A slot can try for a fence when it is `READ_CONFIRMED`, or `READ_WAITING`
and causal. `emit_fence` checks `read_position` again: a possibly lost
minimum moves the slot to `READ_REJECTED` with `RESTARTED`, and a later
number still waits. With the prerequisites in invariant 7 met, it emits
`READ_READY` with `{cookie, applied, epoch, view}`, tagged with the slot's
index. It then sets `application_busy` and moves the slot to `READ_FENCED`.

`application_busy` is the fence the replication and checkpoint modules
also take for APPLY, CAPTURE and INSTALL. APPLY and CAPTURE wait while it
is set; the checkpoint module's INSTALL waits for any fence it does not own
itself; the boot INSTALL runs before the replica first enters NORMAL, so
before any read fence can exist. One flag therefore serializes read fences
with each other and with application mutation, so `fence.applied` is the
exact state the adapter captures. While another fence is held, a ready
read stays where it is.

`vsr_reads_complete` frees the fenced slot and clears `application_busy`
whatever the completion's status. A failed `READ_READY` abandons that local
delivery and does not fence the replica (the core's completion handling in
`src/core.c` maps no failure for it). A completion whose tag names a slot
out of range or not `READ_FENCED` is `VSR_FAILURE_INVARIANT`.

### Rejections and deadlines

A rejection is a `REPLY` to the cookie as route, with an all-zero request
ID, op zero, an empty result, the replica's view and primary, the current
membership, and the slot's status. The slot is freed as soon as the
`REPLY` is emitted: a REPLY completion only releases buffers, so there is
nothing to wait for. A `REPLY` that cannot be emitted is tried again on
later polls.

On each slot it visits, the poll first checks the deadline. Once time is
set, a slot in `READ_WAITING`, `READ_ROUND` or `READ_CONFIRMED` whose
`deadline_ns` has passed becomes `READ_REJECTED` with `TIMEOUT`. A zero
deadline therefore expires as soon as a poll visits the slot with time set.
Before the first `TIME` event no deadline expires. A
`READ_FENCED` slot has no deadline: the adapter must complete it.

### Invalidation

Two places invalidate pending reads (`reject_pending`). Both reject every
`READ_WAITING`, `READ_ROUND` and `READ_CONFIRMED` slot, clear `active` and
`retry_at`, and leave `READ_FENCED` slots alone. A fence already granted
stays valid across the change, as the contract says.

- `vsr_reads_normal`, at every NORMAL installation: `NEW_EPOCH` if the
  epoch differs from the one the module last recorded, `BUSY` otherwise.
  It then records the epoch, view and `inherited_end`.
- `vsr_reads_poll`, whenever the recorded epoch or view differs from the
  replica's or the replica is not NORMAL: `NEW_EPOCH` if the epoch moved,
  otherwise `NOT_PRIMARY` while NORMAL and `BUSY` while not. It records the
  epoch and view and clears `established` and `noop_op`. It does so on
  every poll while the replica is not NORMAL.

Acknowledgments are never reused across rounds: a new round clears
`acknowledged`, and an acknowledgment must match the round's nonce.

### Polling

`vsr_reads_poll` does at most one unit of work and returns whether it did
any. In order:

1. invalidation, if the epoch or view changed or the replica is not
   NORMAL, counting as work when it rejected a read or ended a round;
2. one slot action, scanning all slots from `cursor` (which advances past
   each slot visited, so no slot starves): a deadline rejection, a
   rejection `REPLY`, a restart rejection at the fence check, or a fence;
3. `poll_round`: end an emptied round, re-arm a due retry, or send one
   probe;
4. `start_round`: propose the establishing NOOP, or start a round.

`vsr_reads_deadline` reports the earliest of the active round's `retry_at`
and the deadlines of waiting, in-round and confirmed slots, or
`VSR_NO_DEADLINE` when there is none.

### Operation tags

Every operation carries a 64-bit tag: the kind in the low 32 bits and an
index in the high 32. The kinds start at `VSR_TAG_READ_FIRST` (1024), the
top range of the extension's tags:

| Kind | Operation | Index |
| --- | --- | --- |
| `READ_SEND` | `SEND` of a probe or acknowledgment | member index for a probe; `VSR_INDEX_NONE` for an acknowledgment |
| `READ_READY` | `READ_READY` | slot index |
| `READ_REPLY` | rejection `REPLY` | 0, unused |

Only `READ_READY` completions change state. `SEND` and `REPLY` completions,
and any other kind in the range, are ignored.

### Stop

`vsr_reads_stop` ends the round and frees every slot, fenced ones included,
without emitting anything. The core calls it, through `vsr_protocol_stop`
and `vsr_extension_stop`, when it quiesces the protocol: at STOP and at a
latched failure. It leaves `application_busy` as it is. A `READ_READY`
still outstanding completes through the core's quiesced path, which no
longer calls the module.

## Edges

- **Extension (`src/extension.c`, `src/extension.h`; [core/overview.md](overview.md)).**
  It plans and initializes this arena and dispatches to the module:
  - events reach `vsr_reads_event` last, after the epochs, transition and
    checkpoint modules, and messages are dropped before any module while
    the replica is STARTING;
  - `vsr_reads_poll` runs last in the extension poll, which the
    replication poll calls after its boot, request, store and sync work and
    before its commit, notification, reply and APPLY work;
  - completions with a tag kind of `VSR_TAG_READ_FIRST` or more come here;
  - the extension's deadline is the minimum over its modules;
  - `vsr_extension_normal` calls `vsr_reads_normal`, and
    `vsr_extension_stop` calls `vsr_reads_stop`.
- **Replication (`src/protocol.c`, `src/protocol.h`;
  [core/replication.md](replication.md)).** It owns what this module reads and calls:
  - `vsr_protocol_emit` copies each emitted message, nonce, reply and fence
    (`src/owned.c`), so the module emits values from its stack;
  - `vsr_protocol_ready`, `vsr_protocol_noop`, `vsr_protocol_awaits` and
    `vsr_protocol_nonce`; a nonce counter or a log end near exhaustion fails the
    replica there with `VSR_FAILURE_EXHAUSTED`;
  - `log_end`, `stable_end` and `stable_commit`, the current membership,
    this replica's index in it (`self`) and the epoch phase;
  - `last_normal_view`, `survived` and `origin` for the restart check;
  - `application_busy`, the fence shared with APPLY and INSTALL.

  `vsr_protocol_normal` is the only place that sets NORMAL, and it calls
  `vsr_extension_normal`, so `inherited_end` is reset at every NORMAL
  installation.
- **Transition (`src/transition.c`; [core/transition.md](transition.md)).** It sees every
  message before this module and drops a `READ_PROBE` or `READ_ACK` whose
  cluster or epoch differs from the replica's, whose sender is this replica
  or not a current member, or whose view is older or newer than the
  replica's. It also drops a `READ_PROBE` whose sender is not the primary
  of its view. The module's own checks repeat these.
- **Epochs (`src/epochs.c`; [core/epochs.md](epochs.md)).** An epoch change leaves
  NORMAL with view 0 and the phase `VSR_EPOCH_TRANSFERRING`, and returns
  through `vsr_protocol_normal`. Reads see that as a state, epoch and view
  change.
- **Checkpoints (`src/checkpoint.c`; [core/checkpoint.md](checkpoint.md)).** CAPTURE takes
  and waits on `application_busy`, so a capture never overlaps a fence.
- **Validation (`src/validate.c`; [core/validate.md](validate.md)).** It validates the
  barrier, the probe and acknowledgment nonces, and requires
  `pending_reads` to be nonzero, before this module runs.
- **Core (`src/core.c`; [core/overview.md](overview.md)).** It takes the event's lease
  before the module runs and releases it afterwards, or discards it when the
  module returns `VSR_AGAIN` or `VSR_EINVAL`. It reports no failure for a
  failed `READ_READY`, `SEND` or `REPLY` completion. `vsr_after` gives the
  module its deadlines: none before the first `TIME` event.
- **I/O layer.** `src/io/codec.c` encodes the probe and acknowledgment
  bodies, and `src/io/loop.c` hands `READ_READY` to the application.

## Failure handling

- **Full slots** return `VSR_AGAIN`; the host offers the read again later.
  A duplicate cookie returns `VSR_EINVAL`. Neither consumes the event.
- **Wrong replica or state** at admission: a `NOT_PRIMARY` or `BUSY`
  rejection.
- **Possibly lost dependency.** A nonzero minimum from an earlier restart
  outside the report is rejected with `RESTARTED`; applying through the
  same numeric position in the new history cannot make it safe.
- **Lost probes, lost acknowledgments and failed SENDs** are all repaired by
  the round's retry, which re-probes the members that have not answered.
  The round itself has no timeout; the deadline of each read and route it serves
  ends it.
- **A failed acknowledgment emission** drops the probe; the round's retry
  probes again.
- **No quorum.** The round retries until every member read has timed out and no
  route waits for it, the view or epoch changes, or the replica leaves NORMAL.
- **View, epoch or state change.** Pending unfenced reads are rejected
  (invariant 9), and the next round needs a new establishment.
- **Deadline.** `TIMEOUT` before the fence; nothing after it.
- **Failed `READ_READY`.** The slot is freed and the application released;
  the replica is not fenced.
- **Inconsistent completion** (a `READ_READY` tag naming a slot that is not
  fenced): `VSR_FAILURE_INVARIANT`. An arena that cannot be laid out at init
  also fails with `VSR_FAILURE_INVARIANT`.
- **Exhaustion.** Drawing a nonce once the counter reaches
  `UINT64_MAX - 1`, or proposing the NOOP once `log_end` does, fails the replica with
  `VSR_FAILURE_EXHAUSTED`, as does a retry deadline that would overflow
  the clock. The failure stops the protocol, which frees every slot.
- **Output pressure.** An emission made from a poll (probe, fence,
  rejection, NOOP) is tried again on a later poll when the core has no
  room. No state moves until it succeeds.

## Tests

- `tests/unit/reads.c` drives the module alone against doubles of the
  replication functions:
  - `rounds_for_routes`: a round for a route without an established view, which
    takes no read along and proposes nothing; only a round that started after the
    route asked counts, and only in the same view and epoch (invariants 3, 4
    and 9);
  - `quorum_and_fence`: duplicate, foreign, wrong-floor and wrong-nonce
    acknowledgments do not count; the fence waits for `min_op`; a fence
    survives a view change and its own deadline, and its completion
    releases the application (invariants 6 to 10);
  - `fresh_cohorts`: a read admitted during a round waits for the next
    round's new nonce, and old acknowledgments do not confirm it
    (invariant 4);
  - `noops_causal_and_deadlines`: one NOOP while unestablished, and a
    single-member round confirms without probes; causal reads on a backup;
    `NOT_PRIMARY` for a linearizable read on a backup; a zero deadline
    expires once time is set (invariants 3, 10, 12);
  - restart cases: causal and linearizable reads respect both boundaries of
    the report, ignore the number for zero minima, wait for a future number,
    and are rejected when leaving NORMAL; the fence check and the priority
    of `NOT_PRIMARY` and `BUSY` are tested separately (invariants 7, 9, 10);
  - `retry_and_view_change`: a failed SEND waits for the retry deadline,
    which re-probes; a view change rejects and clears the deadline
    (invariant 9, decisions/read-probe-retry-deadline).
- `tests/integration/reads.c` runs in-memory clusters:
  - `empty_log_establishment`: establishment through one NOOP on one and
    three members, and no further NOOPs;
  - `quorum_and_application_fence`: `count - faults` acknowledgments with
    n=4 and f=1, duplicates ignored, the fence holding APPLY, INSTALL and
    CAPTURE, and old-round duplicates not confirming a new read;
  - `backup_causal_and_deadline`: causal reads on a full backup,
    rejections on a backup and a witness, and `TIMEOUT`;
  - `reused_position_after_restart`: durable replicas boot with a seeded
    restart report, replace an old position and refuse reads of it while
    still serving reads of covered positions.
- `tests/integration/failures.c` (`read_ready_failure`): a failed
  `READ_READY` releases the application without fencing the replica.
- `tests/integration/capture.c` (`hint_deferred_by_fence`): a checkpoint
  hint waits for a held read fence.
- `tests/integration/lifecycle.c`: `stop_matrix` stops a replica with a
  `READ_READY` outstanding and drains it to STOPPED; `failure_matrix`
  completes one with every failure status and sees no failure latched.
- `tests/regression/limit_from_deposed_primary.c`: a primary cut off from its
  group never answers LIMIT; one that leads does after one round, without an
  entry; acknowledgments from before a change of view count for nothing; a read
  waiting on an unestablished view isn't granted by the round.
- `tests/fuzzy/scenario.c`, run by `tests/fuzzy/cluster`,
  `tests/fuzzy/cluster_extended`, `tests/fuzzy/cluster_late_votes`,
  `tests/fuzzy/cluster_late_membership` and `tests/fuzzy/cluster_room`: the
  scheduler issues read barriers, and with profile flag 64 issues them right
  before crashes, partitions and time advances. Every fence must satisfy
  `min_op`, a linearizable fence must cover the commitment at admission,
  and it must come from the primary of its epoch and view. The cluster
  host in `tests/lib/memory_cluster.c` also checks that no fence overlaps a
  mutation, that each cookie is fenced at most once, and that
  `fence.applied` is the application's position.

## Known limits

- One round at a time. A round that cannot reach a quorum holds every later
  linearizable read in `READ_WAITING` until its own reads time out and its routes
  are answered, or the view changes. A read with no deadline waits until then.
- One fence at a time per replica, shared with APPLY, CAPTURE and INSTALL.
  A slow fence holds application progress, and busy application work
  delays fences; a confirmed read can time out waiting.
- `pending_reads` bounds every non-free slot, including rejections waiting
  to be emitted and fences outstanding.
- STOP, or a latched failure, frees admitted reads without a reply.
- Before the first `TIME` event no read deadline expires and no probe is
  sent again, so a lost probe holds its round until time is set.
- A linearizable read that needs the view's first NOOP waits until the store has
  room for that entry, or until its deadline. On an established primary, and for
  a causal read, room doesn't matter.
- A causal read waits on its own replica until its covered `min_op` is
  applied there. A read with no deadline and an unapplied minimum or a
  later restart number waits until the view, epoch or state changes, or
  the replica stops.
- A causal read on a NORMAL member that is not full, or while the replica
  is transferring an epoch, is rejected with `NOT_PRIMARY`, as a
  linearizable read on a backup is.
- Probes go only to the current membership, and `count - faults` is
  computed from it. While an epoch is transferring the primary is not
  "full normal", so no round starts and acknowledgments are dropped.
