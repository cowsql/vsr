# Adapter reference

[include/vsr.h](../include/vsr.h) defines the public types and entry points.
[docs/design/model.md](design/model.md) defines the failure model and
guarantees, and the [protocol contract](protocol.md) defines quorum and message
rules. This reference specifies how an adapter drives an instance and implements its external operations.
Its entry points are `vsr_layout`, `vsr_init`, `vsr_step`, `vsr_step_many`,
`vsr_get_status` and `vsr_deinit`; the core makes no callbacks.

The other public headers document their own calls and return codes.
[include/vsr-io.h](../include/vsr-io.h) hosts cores over io_uring: it executes
SEND, LOAD, STORE, SYNC and RECLAIM itself and forwards APPLY, READ_READY, the
snapshot operations, REPLY and RELEASE of caller leases under the rules below.
[include/vsr-client.h](../include/vsr-client.h) is a client's request
bookkeeping, and [include/vsr-sim.h](../include/vsr-sim.h) a deterministic
simulated executor for tests.

## Initialization

Zero reserved fields and initialize every option explicitly; there are no
implicit capacity or timeout defaults. `cache_line_bytes = 0` selects 64-byte
alignment. Other values must be powers of two; the returned arena alignment also
satisfies the alignment of every internal type. `vsr_layout` validates options,
checks size arithmetic, and includes progress reserves in its result. `vsr_init`
requires at least that size and alignment and copies all option/seed metadata.
Both calls return `VSR_EINVAL` for a NULL argument, a zero ID or limit, a
nonzero reserved field, an unknown mode or policy, an invalid seed membership,
`heartbeat_ns = 0`, `view_timeout_ns <= heartbeat_ns`, a zero `retry_ns` or
`transfer_timeout_ns`, or a `*_ns` option or `checkpoint_interval` equal to
`UINT64_MAX`. `NEW` requires this replica in an epoch-0 seed and `join_role =
MEMBER_NONE`; `JOIN` requires it absent from the seed and `join_role` FULL or
WITNESS; `RECOVER` accepts NONE, FULL or WITNESS. A seed with more than
`VSR_MAX_MEMBERS` members, or limits that fail the rules below, return
`VSR_ELIMIT`. `vsr_init` returns `VSR_EINVAL` for misaligned memory or memory
overlapping the options, seed or `out`, and `VSR_ELIMIT` for a size below the
layout. It clears `*out` on every error except when `out` is NULL or lies
inside the arena, which returns `VSR_EINVAL` without writing through it. From
`vsr_init` on, `vsr_status.configuration` is never NULL: it describes the seed
as a STEADY epoch with no predecessor and a zero boundary, the genesis
configuration under `NEW` and a discovery hint under `RECOVER` and `JOIN`,
until a recovered or learned descriptor replaces it.

Cluster, replica, and process-incarnation IDs must be nonzero. Incarnations must
be unique across all starts in the cluster, including starts after storage loss.
Only one live instance may use a replica ID or its logical store. Replica IDs
are stable across membership changes and independent of transport addresses.

| Start mode | Seed and store | Startup behavior |
| --- | --- | --- |
| `NEW` | Common epoch-0 membership containing this replica; empty store | Establish the agreed genesis state and initialize storage |
| `RECOVER` | A seed that names a current member; matching local store if available | Restore local state and perform quorum recovery when required; a learner resumes warm-up and a removed donor resumes or finishes handoff |
| `JOIN` | Known membership excluding this replica, which never voted in any group; empty store | Warm as `join_role` without voting; await logged admission |

The first step starts asynchronous `LOAD_RECOVERY`. `NOT_FOUND` means no
initialized store. `NEW` and `JOIN` latch `VSR_FAILURE_IDENTITY` on an existing
store, as does `RECOVER` on a cluster, replica or durability mismatch, and any
mode on `VSR_IO_REFUSED`: a store that the adapter's options don't fit.
Corruption latches `VSR_FAILURE_STORAGE`. Under `RECOVER` an adapter may take a
damaged store out of use and complete the load `NOT_FOUND`; once the load has
completed, it never swaps the store. Under `RECOVER` an absent store requires
quorum recovery, never automatic bootstrap. An intact replicated-mode store
keeps the installation fences that tell the core where the replica may have
voted, even if ordinary writes did not survive. The persisted hard-state role records
whether application state is being maintained; it does not grant a vote to a
replica absent from the membership. A restarted learner resumes nonvoting
warm-up in that role. When no store survives (replicated mode, or a durable
crash before the first SYNC), a replica in the seed starts in its seed role; one
absent from the seed warms up as `join_role`, or as a witness under
`MEMBER_NONE`. A surviving store's persisted role takes precedence. Warm-up is
continuous: a WARMING learner rediscovers the members it knows every heartbeat
and catches up, or follows a later epoch, until a reconfiguration admits it.

Start a replica again with a seed that names at least one current member of the
group, also when its store survives. Every member that the store names may have been
removed while the replica was down, and a RETIRED one answers nothing and redirects
nobody. While the replica's epoch is older than its seed's, it asks the members of the
seed for the later one, beside its other work (docs/protocol.md "Epoch handoff and
witnesses"). With a store, a seed that isn't newer than it adds nothing. A running
replica can fall as far behind: every member in its `vsr_status.configuration` and in
its seed has left the group. It can't find the group by itself. Stop it, and start it
again with its store and such a seed.

A replica that may have voted in any group restarts with `RECOVER`, whatever
its seed, and never with `JOIN`. `JOIN` states that the replica never voted.
The core believes it, and a false `JOIN` can lose a write that a client was told
is OK. `RECOVER` with a missing or set-aside store owes quorum recovery. In
an epoch that names the replica and has `f > 0`, it ordinarily votes only
after recovery from `q` other members, unless it has already settled the debt
as a learner. See the [later-number exception](protocol-restart.md#members-that-join-a-later-number).
The hard state's `recovery_owed` records `VSR_OWED_STORE` until this debt is
paid, even across epochs and restarts that find an intact store.

With `VSR_REPLICATED` and no lost-store debt, a restart with an intact store
owes `VSR_OWED_RESTART` only in the stored epoch, and only if the stored
current group names the replica and the phase is INSTALLED or STEADY. In
TRANSFERRING, or outside the current group, it can resume without new debt.
The restart debt does not carry to a later epoch. `VSR_OWED_NONE` means no
debt. A learner that still owes recovery can settle it while warming up:
`q` members of the group it follows must answer with a history that has no
RECONFIGURE ending their epoch (docs/protocol.md "Restart and persistence").

A RECONFIGURE that names more than `f` replicas owing a quorum recovery, with
`f` of the new group, never finishes its handoff, and by then the old group takes
no more writes. Nothing in the core refuses it. Count a learner that restarted
without a usable store among them until it has settled. The status doesn't show that.
A learner has settled once it has been `WARMING` in the group's epoch, with phase
`STEADY`, for a few heartbeats while `q` members of the group were `NORMAL`, the
primary among them, and no RECONFIGURE was under way. One that never voted in any
group can also be started with `JOIN` and an empty store before the RECONFIGURE, and
then owes nothing from the start.

A learner that is behind counts too. Before you propose a RECONFIGURE, read
`vsr_status.epoch` of each learner that it names. One that isn't yet in the epoch
which the RECONFIGURE ends, the request's routing epoch, is unavailable. Together
with the members that are down or lost their state, at most `f` of the new group may
be. A learner that is in that epoch then is still in it when the handoff starts, since
only one handoff runs at a time. One that was named while it was behind may know only
members that have retired, and then it never hears of its group by itself: start it
again with its store and a seed that names a current member, as above.

Only a `HARD_RECOVERING`, `HARD_TRANSITIONING` or `HARD_RETIRED` record with
epoch phase `TRANSFERRING` may have `epoch.boundary > committed`
(docs/protocol.md "Authority and quorums"). A `HARD_RETIRED` one belongs to a
member that a later epoch left out: it retired without that epoch's history, and
its status shows the same epoch, phase and commitment. A later-epoch seed is
only a membership hint: JOIN first discovers the full committed epoch
descriptor, then initializes its store.

Transaction 1 of a previously empty store contains `STORE_IDENTITY` and initial
hard state. Identity is immutable, independent of process incarnation, and
preserved through checkpoint restoration. Restoring a peer's checkpoint must
not replace the destination's local replica identity or transaction sequence.
A full replica receives `SNAPSHOT_INSTALL` before any `APPLY`; a NULL checkpoint
means reset to the cluster's agreed genesis application state.

All limits are positive. Members per membership and spans per blob are not
limits: the compile-time caps `VSR_MAX_MEMBERS` (16) and `VSR_MAX_SPANS` (8)
bound them, the same in every build of the header, and validation refuses a
membership or a blob above a cap with `VSR_ELIMIT`. `message_bytes` must fit
the checked sum of one maximum command and one maximum checkpoint manifest;
`batch_entries` must fit the log cache.
The planner rejects capacities that cannot support minimum protocol progress,
returning `VSR_ELIMIT`. It requires `input_leases >= transfers + 8`. This covers
retained snapshot generations named by immutable offers, the selected source
history, snapshot adoption, one incoming history chunk, a comparison load, and
control/completion progress. It requires `pinned_payload_bytes >=
message_bytes + 2 * command_bytes + (transfers + 3) * manifest_bytes + result_bytes`,
with checked arithmetic. These are conservative implementation reserves, not
protocol message-size limits; ordinary STORE/APPLY/transfer batches remain
bounded by the configured batch limit and available completion budget.
Admission additionally reserves space for each operation's maximum completion.
Limit exhaustion must defer new work before consuming those reserves.
Entry-count, command, result, manifest, and message limits are deployment
compatibility requirements; there is no peer negotiation.
Replicas in a deployment use identical values for those limits. Operational
queue/cache capacities, timing, and checkpoint intervals may differ. The planner
checks all completion-size arithmetic, including `batch_entries * result_bytes`.
APPLY batches may be shortened to fit current reservations. A legal maximum-size
command must remain processable with its maximum-size result and a checkpoint
manifest; otherwise `vsr_layout` returns `VSR_ELIMIT`.

`VSR_API_VERSION` identifies the source contract. It is not a wire, storage, or
application-schema version. Build adapters and the library against the same
header. The deployment owns codec/schema compatibility; it must not negotiate
away quorum, durability, identity, or retention requirements. The io_uring
host uses `VSR_IO_WIRE_VERSION` 3 for peer frames and `VSR_IO_STORE_FORMAT` 3
for its `log` file. It rejects older frames and refuses older logs without
replaying or replacing them (`VSR_IO_STORE_REFUSED_FORMAT`). Checkpoint
client-table files still use format 2 and do not hold hard state.

## Driving the core

`vsr_step(v, NULL, &update)` and `vsr_step_many(v, NULL, 0, &update)` drain ready
work. Before every call, provide `update.ops` and a positive `update.capacity`.
The other update fields are outputs. Input and output arrays must not overlap
each other, the arena, or pinned objects. Serialize all calls on an instance.
A NULL, misaligned or zero-capacity output array, NULL `events` with a nonzero
count, or an overlap with the arena returns `VSR_EINVAL` with zero `count`,
`consumed` and flags and the current deadline. An event's `status` is zero
except for COMPLETE, and its `lease` is zero exactly when its `data` is NULL.

Each return, including an event error, reports:

| Output | Meaning |
| --- | --- |
| `consumed` | Exact accepted prefix; resubmit only the suffix |
| `count` | Valid operations in the caller's output array |
| `deadline_ns` | Absolute replacement timer deadline; `VSR_NO_DEADLINE` cancels it |
| `MORE` | Runnable work remains; drain without new input |
| `OUTPUT_FULL` | Additional output needs slots; implies `MORE` |
| `INPUT_BLOCKED` | The next event needs resources released by other work |
| `STATE_CHANGED` | State, role, epoch, transition phase, view, restart number, survived position, `waiting` or latched failure changed |

`VSR_OK` means all input was consumed and no immediately runnable work remains;
external operations may still be outstanding. `VSR_AGAIN` indicates a work budget
or capacity boundary, even if all input was accepted. `VSR_EINVAL` identifies an
invalid event or argument; `VSR_ELIMIT` identifies a permanent size or capacity
violation. An event error leaves that event unconsumed and preserves earlier
accepted events and output. Neither a negative result nor `AGAIN` rolls back work.
`MORE` promises progress: a drain either advances the protocol or returns
without `MORE` once nothing runnable remains. It never spends its work undoing
its own earlier work, such as releasing a cache entry it loaded for a peer
before that peer is served, and retries are coalesced under timers rather than
spun; a host that drains on `MORE` and services completions fairly reaches an
idle return.

Dispatch all returned operations before reusing the array. Queue immediate
completions and feed them back after dispatch; do not call into the core
reentrantly. On `MORE`, drain before adding requests. If blocked without `MORE`,
service completions and time rather than repeatedly offering the same request.
Reorder an adapter queue when a blocked proposal precedes a needed completion.
A peer MESSAGE that waits on the replica's disk or completions (PREPARE entries
without a free cache slot, a fetch, a READ_PROBE) is dropped, not refused; its
sender repeats it.
Completions, STOP, and lease release retain progress capacity under saturation.

`VSR_EVENT_RESTART` is a local operator event, not a peer message. Use ID 0
and a leased `vsr_restart_order`: `gone_count` is at most `VSR_MAX_MEMBERS`,
the listed IDs are nonzero and strictly increasing, unused IDs are zero,
and only `VSR_RESTART_LOSSY` is allowed in `flags`. A malformed order or one
naming the local replica returns `VSR_EINVAL` unconsumed from the core. The
io_uring host queues it as a caller CORE event, like READ, and refuses it
after STOP. The core consumes a valid order in the states that take READ,
releases its lease normally, and takes no restart action.

`vsr_status.restart` names the history of the last normal view, not the
number of an in-progress view. `vsr_status.survived` is that history's
survived position, zero before any restart. During a live join to a later
number, `restart`, `survived`, `committed` and `applied` continue to report
the old history until the new installation record is safe under the storage
policy. They then switch together; `committed` and `applied` may go back
at that switch, not under the old number. The new record is NORMAL for a
member (with phase INSTALLED when completing a handoff), or nonvoting for a
learner. `view` and state can change before that switch.

The host must follow the operations it receives, not infer working progress
from these status fields. A RESTORE can reset working storage and the
client table to a lower base; SNAPSHOT_INSTALL can reset the working
application to that base, before the new number is public. APPLY then follows
the installed base. After a crash the core starts from the recovered revision,
not the previous process's public tuple. `VSR_WAITING_OPERATOR` is defined for
a group that needs an operator order; the core does not set it.

Supply `TIME` regularly, including under sustained traffic. Its ID is monotonic
nanoseconds in one local clock domain, below `UINT64_MAX`; values may repeat,
and a decreasing TIME returns `VSR_EINVAL`.
Other events use the last accepted time. The first TIME establishes the origin;
protocol timers and read deadlines do not fire beforehand. A returned deadline
is the time at which the core next has work to do if no other event comes
first: supply a TIME then. A deadline at or before the last TIME comes only with
`MORE` or an event error, so a host that sleeps until the deadline does not spin
while an operation is outstanding. Early timer wakeups are harmless.
`batch_delay_ns = 0` disables intentional delay; positive
values bound it from the first queued entry. Heartbeats and retries cannot wait
for application batching. Counter or time arithmetic must fail before wrapping.

Deterministic replay records options, event values and order, call boundaries,
and output capacity. Replace process-local pointers with stable recorder handles.
Operation IDs are unique within an instance, not across starts; the adapter must
drain old work before reusing storage or associate completions with an instance
generation.

## Ownership and resource accounting

Leases over input graphs, operation pins, completions and the limits that
admission counts are in [Ownership and resource accounting](vsr-api-ownership.md).

## Requests, replies, and reads

Request identity and retries, reply handling (including restart notices), and
read barriers are in [Requests, replies, and reads](vsr-api-requests.md).

## Indexed storage

The store provides immutable logical revisions, not full physical copies of
each revision. Sequence 0 denotes the empty store. Transactions begin at 1 and
continue from the recovered sequence without gaps. Apply changes in array order
and transactions in sequence order, regardless of physical write scheduling.

| Change | Required fields and behavior |
| --- | --- |
| `IDENTITY` | `first=0, count=1`; immutable identity, only in transaction 1 |
| `APPEND` | `first>=1, count>0`; consecutive entries at the current log end, or held ones, unchanged and below the end, stored again: log, end and index stay |
| `TRUNCATE` | `first>committed, count=0, data=NULL`; remove suffix starting there |
| `CLIENTS` | `first=0, count>0`; update latest completed client records |
| `HARD_STATE` | `first=0, count=1`; replace protocol metadata without weakening fences or decreasing `promised` |
| `PUBLISH_CHECKPOINT` | `first=0, count=1`; replace recovery anchor without resetting live state |
| `RESTORE_CHECKPOINT` | `first=0`; replace the base with `count=1, data=checkpoint`, or with `count=0, data=NULL` for the empty state at op 0 |
| `TRIM` | `first>=1, count=0, data=NULL`; remove covered log entries below first |

APPEND and CLIENTS arrays each contain at most `batch_entries` items. Every
transaction has at most `VSR_MAX_STORE_CHANGES` changes, each change type at
most once and PUBLISH and RESTORE never together; TRUNCATE comes with
HARD_STATE. TRUNCATE followed by APPEND replaces an uncommitted suffix.

RESTORE replaces the checkpoint and completed-client table with the base's,
or leaves no checkpoint and an empty table if the base is empty. With base op
`b`, the log begins at `b + 1`. If the old `log_begin` was at or below `b + 1`,
entries through `b` go and those above it stay by reference. Otherwise the
entire old log goes: it does not continue the base. The new end is the greater
of `b + 1` and the old end if any entries stay, and `b + 1` otherwise. The
retained-request index is rebuilt from the surviving entries.

A RESTORE transaction holds only RESTORE and HARD_STATE, which commits at
least `b`. Commitment may go back only in such a transaction and only if
`VSR_VIEW_RESTART(view) > VSR_VIEW_RESTART(last_normal_view)` in its hard
state. Other view and epoch fences still apply. The core then compares the
retained suffix with the selected history: a later TRUNCATE+APPEND replaces
it from the first divergent
uncommitted entry, a TRUNCATE alone without room for the APPEND, which follows
once there is some, and a TRUNCATE removes entries past the selected log end.
Missing suffix entries arrive through bounded later APPENDs;
no voting or normal service resumes before the selected history is installed.
RESTORE neither installs nor deletes an application image, nor does it reset
local identity or storage sequence. An old image is deleted only by its DROP,
after the RESTORE that displaced it is on media. On witnesses RESTORE installs
only the anchor, if any, and protocol indexes.

Store and return every hard-state field, including `promised`, `survived`,
`origin`, `partial` and `recovery_owed`. `promised` is zero or a view at least
`VSR_VIEW_FIRST(1)` and below `UINT64_MAX`. The restart report says which
older histories are known to survive: `survived < log_end` in the resulting
revision and `origin < VSR_VIEW_RESTART(last_normal_view)`, except that both
report fields are zero before any group restart. `partial` is 0 or 1; when
set, the suffix above commitment has not been compared with the history of
the installed base. A foreign RESTORE keeps the old report on disk only if
its survived position fits at or below the new base; otherwise it clears
both report fields. The new installation record copies the selected report
and clears `partial`.

Maintain an index from client ID to its latest retained log entry. APPEND,
TRUNCATE, RESTORE, and TRIM update that index atomically with the log. Completed
client records form a separate index. Replaying old results must not overwrite
a record for a later request. The core merges both indexes with in-flight state
to deduplicate without scanning an unbounded log on each cache miss. Witnesses
do not generate application-result records; client queries receive NOT_PRIMARY.

| Load | Success data in `vsr_loaded.items` |
| --- | --- |
| `RECOVERY` | Exactly one `vsr_recovered`; returned sequence equals recovered sequence |
| `LOG` | Consecutive `vsr_entry[]` beginning at `first`; `next=first+count` |
| `CLIENT` | Zero or one latest completed `vsr_client_record` for `client` |
| `REQUEST` | Zero or one latest retained `vsr_entry` for `client`, executed or pending |

RECOVERY ignores the requested sequence. Other loads read exactly that sequence.
For LOG, obey both byte and count bounds, return `next=end` when complete, and
never return empty nonterminal success. Empty ranges are valid. For other loads,
`next=0`; absent client/index records are successful count-zero results with
NULL items. The recovered row's `clients_through` is the op of the newest
completed client record of that revision, the checkpoint's table included. A
replay doesn't store the results through it again, so none may be missing. The
core uses it up to the recovered commitment; 0 is always allowed and costs only
records.
Entirely uninitialized storage returns RECOVERY/NOT_FOUND. The only
other expected NOT_FOUND is a one-entry LOG load at a selected checkpoint's op,
which the core issues to learn whether that entry is retained; NOT_FOUND on any
other load, like a hole in retained history, fences `VSR_FAILURE_STORAGE`.
A result with more than `max_count` items or more than `max_bytes` payload
bytes returns `VSR_ELIMIT` unconsumed; a wrong `sequence`, `next` or entry
range, or a record for another client, is consumed and fences storage.
`max_count` is 1 except for LOG.
Because LOAD addresses an exact retained revision, compaction of a newer revision
cannot make its entries disappear. A requested range outside a known retained
range is expected absence; an issued valid read losing its data is not. The
core therefore never issues a LOAD below the range that the named revision
retains: a TRIM or RESTORE bounds later loads as soon as its STORE completes,
before it is durable, even though offers keep describing the safe revision.
Non-LOG loads use `first=end=0`; RECOVERY uses sequence 0 and a zero client ID.
LOG uses a zero client ID. All returned blobs obey both the operation's byte
budget and their per-object limits. The recovered log/checkpoint bounds are the
same as those for a log offer in the protocol contract.

STORE success means the complete transaction is readable and independent of its
operation pin, not necessarily durable. SYNC success certifies all transactions
through its argument as crash-durable. For example, STORE(41), STORE(42), and
SYNC(42) can share physical writes and one flush, but each receives a completion.
SYNC may be issued before earlier STORE completions; the adapter enforces that
dependency. Accept SYNC in both durability modes. In replicated mode most
transactions need only STORE completion, but the core waits for SYNC at the
handoff and later-number installation fences in
[the protocol contract](protocol.md#restart-and-persistence).
The core accounts for out-of-order completions before advancing its readable
and durable prefixes.

`ROOM` and `CLIENT_ROOM` report how many entries and new clients the store still
takes; `include/vsr.h` says how they count. Short of
entries, a primary's requests wait without a reply, as does a linearizable read
that needs the view's first NOOP, and a backup takes the part of a PREPARE that
fits. A full replica without room for another entry also takes a checkpoint by
itself, in any state, for as long as something is applied since the last one, so
report room again once that let the log shrink. The core has taken what it emits
off both numbers: give them again after each STORE, the same ones too. Without
these events there is no limit. The io_uring host sends both events by itself:
its store holds back what a checkpoint needs, reports the rest, shows it as `room`
in its status, and refuses to attach to a log too small for that
(`include/vsr-io.h`, "The smallest log").

Recovery discards torn transactions and their dependents and exposes a complete
prefix. Previously acknowledged durable transactions cannot be discarded.
RECLAIM permits collecting revisions below its argument after independent
readers drain, without deleting data reachable from retained revisions or
checkpoints. No later core load names a reclaimed revision.

## Log and checkpoint transfer

How an adapter fetches log entries and checkpoints from other members and
installs them is in [Log and checkpoint transfer](vsr-api-transfer.md).

## Application operations and failures

APPLY contains one nonempty consecutive committed batch. Execute all entries in
order and return exactly one `vsr_value` per entry, each within `result_bytes`.
A `vsr_applied` whose `count` differs from the batch is a structurally valid but
inconsistent result: the completion is consumed and the replica fences with
`VSR_FAILURE_APPLICATION`. A count above `batch_entries` is instead rejected
unconsumed with `VSR_ELIMIT`, as is a value above `result_bytes`.
Control entries are application no-ops with empty results; a nonzero code or
data for one fences `VSR_FAILURE_APPLICATION`. `through` is the last
entry's op. At most one APPLY is active; execution does not overlap read/capture
fences or INSTALL. Application result codes are deterministic data, including
application-level rejection; an unsuccessful completion indicates inability to
execute the batch and fences the replica.

Completion data is present only for successful LOAD (`vsr_loaded`), APPLY
(`vsr_applied`), and CAPTURE/FETCH (`vsr_checkpoint`). Every other completion has
NULL data and lease zero. Success of SEND/REPLY means buffer access ended, not
receipt by a peer or client. Successful RECLAIM/DROP ends the core's retention
obligation; independent adapter readers can delay physical reclamation.

| Operation or condition | Non-success handling |
| --- | --- |
| SEND | Retry/coalesce protocol work |
| REPLY / READ_READY | Abandon local delivery; client may retry |
| LOAD | Retry transient unavailability; expected absence follows load rules; corruption, unexpected absence, `FAILED`, and `CANCELLED` all fence storage; `REFUSED` of the RECOVERY load latches identity. An adapter whose disk fails a read for now leaves the LOAD uncompleted until it works, or completes it `RETRY` |
| STORE / SYNC | Fence storage on every non-success, including cancellation/retry. An adapter whose disk is full or fails for now leaves them uncompleted until it works; the core takes requests only within its limits meanwhile |
| APPLY / INSTALL | Fence application on every non-success; INSTALL corruption latches snapshot failure |
| CAPTURE | Retry ordinary failures; corruption fences snapshot state; no partial object is adopted |
| FETCH | Retry unavailability or discover another valid offer, after `retry_ns`; corruption fences snapshot state |
| SNAPSHOT_SYNC | `RETRY`: the snapshot is not on media and will not be; drop it and take another, by a CAPTURE after `retry_ns` or a FETCH in a later round. Fence snapshot durability on every other non-success |
| RECLAIM / DROP | Retry cleanup; reported corruption fences the affected storage or snapshot state |
| Identity mismatch / exhausted counter / invariant violation | Fence immediately and latch the corresponding diagnostic |

`vsr_get_status` copies `struct vsr_status`: state, materialized role, epoch,
view, primary, `committed`, `applied` (0 on witnesses), `stored_sequence` (the
contiguous completed STORE prefix), `durable_sequence` (the completed SYNC
prefix), `checkpoint_op`, `transition_op` (the epoch boundary),
`outstanding_ops`, `outstanding_leases`, `waiting` (the `VSR_WAITING_*` causes,
as `include/vsr.h` defines them, that have kept the replica from its work for
`view_timeout_ns`; 0 in FAILED, STOPPING, STOPPED and RETIRED; an onset ahead
is a deadline), `configuration` (borrowed until the next step) and `failure`. `failure` holds the first fatal failure, its triggering
operation and completion status when applicable: `IDENTITY` (store identity or
mode mismatch), `STORAGE`, `APPLICATION`, `SNAPSHOT`, `EXHAUSTED` (a counter or
the clock would wrap) or `INVARIANT` (internally inconsistent state, including a
completion payload above its operation's reservation). Reaching FAILED never
turns an unsuccessful effect into protocol progress. Shape-invalid completions
are API errors and remain unconsumed; structurally valid but inconsistent
storage/application results fence the instance. Diagnostic information remains
available through STOPPED.

STOP is idempotent, disables deadlines, stops new protocol work, and abandons
unissued requests. STOP and a fatal failure discard operations not yet emitted
and free pending reply routes and read cookies without a REPLY. Only TIME,
COMPLETE, STOP, ROOM, CLIENT_ROOM and drain calls are then accepted; any other
event returns `VSR_EINVAL` unconsumed, in STOPPING and in STOPPED alike. Finish or cancel every emitted operation and continue draining
RELEASE outputs; STOPPING starts no retries. FAILED and RETIRED also permit
draining and STOP but, until STOP, consume other well-formed inputs without new
protocol work. Recovery metadata retains its protocol state, not the transient
runtime failure/stop state.

STOPPED means no outstanding operations, pins, or queued releases remain.
`vsr_deinit` then succeeds without freeing the caller's arena; otherwise it
returns `VSR_EBUSY`, and for NULL or an uninitialized instance `VSR_EINVAL`.
Shutdown does not promise a new durable checkpoint or resolve uncertain client
requests. At STOPPED the adapter owns any remaining cleanup;
published recovery data remains subject to store retention and durability.
A runtime restart still follows the recovery rules.
