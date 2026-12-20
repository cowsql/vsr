# Core overview

Covers: `include/vsr.h`, `src/core.c`, `src/internal.h`, `src/owned.c`, `src/objects.c`, `src/objects.h`, `src/checked.c`, `src/checked.h`, `src/extension.c`, `src/extension.h`, `src/shapes.h`
Contract: `include/vsr.h`; docs/design/model.md "Deterministic execution", "Memory, scheduling, and failure"; docs/vsr-api.md "Initialization", "Driving the core", "Application operations and failures"; docs/vsr-api-ownership.md; docs/protocol.md "Authority and quorums"
Tests: `tests/unit/runtime.c`, `tests/unit/layout.c`, `tests/unit/descriptors.c`, `tests/unit/objects.c`, `tests/unit/checked.c`, `tests/fuzzy/checked.c`, `tests/integration/api_contract.c`, `tests/integration/lifecycle.c`, `tests/integration/failures.c`, `tests/integration/header.c`, `tests/regression/pressure_reload.c`, `tests/regression/api_init_out.c`

## Purpose

The core is the deterministic replication state machine behind
[include/vsr.h](../../../include/vsr.h). This doc covers its runtime: the
part that owns the arena, runs the step loop, admits events, builds and
retires operations, counts leases and reserved capacity, latches failures,
and hands everything protocol-specific to the protocol modules. It also
covers four small shared pieces: checked size arithmetic
(`src/checked.c`), logical equality and membership lookups
(`src/objects.c`), the table that joins the four cold protocol modules
to the normal path (`src/extension.c`), and the fixed storage records
(`src/shapes.h`). Each record is a public descriptor followed by the inline
arrays its pointers aim at, sized by `VSR_MAX_MEMBERS` and `VSR_MAX_SPANS`
(`decisions/fixed-descriptor-records`); the header also holds
`vsr_shape_members_size` and `vsr_shape_spans_size`, the only places that
multiply a count by the size of a member or a span. Last, it maps the rest of the core and says which doc holds each
part.

The public contract is [model.md](../model.md), the
[protocol contract](../../protocol.md) and the
[adapter reference](../../vsr-api.md). This doc does not repeat it; it says
how the code meets it and why.

## Invariants

1. **No allocation.** The core allocates nothing. All instance state lies
   in the caller's arena, and the only other memory a call writes is the
   caller's own output (`update`, the output array, `*out`, `*layout`,
   `*status`). `vsr_layout` and `vsr_init` compute the same plan
   (`plan_arena`), so `vsr_init` uses the offsets whose total `vsr_layout`
   reported. No part of the arena is sized by the length of the log or of
   the client table; only the limits and the caps `VSR_MAX_MEMBERS` and
   `VSR_MAX_SPANS` size it.
2. **Exact prefix.** `vsr_step_many` takes events strictly in order. An
   event is either admitted whole or left unconsumed. A refused event holds
   no lease and leaves the clock as it was: admission undoes both and emits
   no RELEASE (`discard_lease`). The protocol side keeps its half:
   `vsr_protocol_event` returns `VSR_AGAIN` only before it retains or
   changes the submitted input (`src/internal.h`).
3. **Bounded step.** Each emitted output, each admission attempt and each
   protocol poll costs one unit of `limits.work_per_step`, and a poll
   performs at most one bounded transition. A relief release rides on the
   unit of the idle poll before it.
4. **Output order.** Queued RELEASEs are emitted before operations, and
   operations in the order they were published.
5. **Operation IDs.** An ID is `generation * operations + slot + 1`. It is
   never zero, never `UINT64_MAX`, and never reused within an instance; the
   slot is `(id - 1) % operations`. When a slot's next ID would reach
   `UINT64_MAX`, the instance fails with `VSR_FAILURE_EXHAUSTED` instead.
6. **Operation graphs.** An operation's descriptor graph lives in the
   slot's own slab from acquisition until its completion is admitted, and
   does not change once published. Payload bytes are never copied: the
   operation holds a reference on each input lease behind them
   ([decisions/operation-descriptor-slabs](../decisions/operation-descriptor-slabs.md)).
7. **Leases.** A live lease has one table slot, indexed by its host ID.
   Its reference count is at least one until it drops to zero, which queues
   exactly one RELEASE. The ID stays indexed, so the host cannot reuse it,
   until that RELEASE is emitted. An unconsumed event never produces a
   RELEASE.
8. **Reservations.** An issued operation reserves the most payload bytes
   its completion can carry and, for LOAD, APPLY, CAPTURE and FETCH, one
   lease slot. New input never takes reserved capacity or, while the
   instance is active, the progress reserve. So a valid completion is never
   refused for lack of room; only a full output array or a spent budget
   can delay it.
9. **Completion cannot refuse.** By the rule in `src/internal.h`,
   `vsr_protocol_complete` returns nothing: a module records what the
   completion means and issues follow-up work from a later poll.
10. **First failure wins.** `vsr_fail` records the first failure code, and
    its operation if any, and never overwrites it. The first failure or STOP
    quiesces the protocol exactly once: protocol-held references are
    released and unissued operations are recycled. Issued operations keep
    their pins until their completions arrive.
11. **STOPPED is empty.** The instance reaches STOPPED only after STOP, with
    every operation slot free, no lease outstanding and no output queued.
12. **Tag ranges.** The protocol's completion tags lie below 256.
    Transition, checkpoint and epochs own the ranges of 256 starting at 256,
    512 and 768; reads owns every tag from 1024. The low 32 bits of a tag
    route its completion; the high 32 bits are free for the owner's own data
    ([decisions/extension-modules](../decisions/extension-modules.md)).
   The protocol's own route completions carry their route index there.
13. **Logical equality.** Objects compare field by field. Blobs compare by
    content whatever their span boundaries; pointer values and padding are
    never compared; a request's routing epoch is not part of its identity.
14. **No wrap.** Size arithmetic in planning is checked and fails with
    `VSR_ELIMIT`. The operation ID generation and the clock are checked and
    fail with `VSR_FAILURE_EXHAUSTED`; a lease's reference count is checked
    and fails with `VSR_FAILURE_INVARIANT`. The other runtime counts
    (outstanding operations and leases, pinned and reserved bytes) are
    bounded by the limits, so they cannot wrap.

## How it works

### The arena

`plan_arena` (`src/core.c`) first validates the options
(`vsr_validate_options`, `src/validate.c`). It then checks the
implementation's own minimums, which [docs/vsr-api.md](../../vsr-api.md)
"Initialization" states: `input_leases >= transfers + 8`, and a
`pinned_payload_bytes` of at least one message, two commands,
`transfers + 3` manifests and one result. A `transfers` above
`UINT32_MAX - 8`, a `batch_entries` above `UINT32_MAX - 4`, or a byte sum
that would wrap is `VSR_ELIMIT` too. It also sets the progress reserve,
`progress_bytes`: the larger of `command_bytes` and `result_bytes`, plus
one manifest. The arena then holds, in order:

| Slice | Count | Aligned to |
| --- | --- | --- |
| `struct vsr` | 1 | arena alignment |
| operation slots | `operations` | arena alignment |
| lease slots | `input_leases` | arena alignment |
| lease hash buckets | `input_leases` | arena alignment |
| seed membership record | 1 | its type |
| per-operation lease holds | `operations * hold_capacity` | arena alignment |
| per-operation descriptor slabs | `operations * stride` | arena alignment |
| protocol arena | 1 | the protocol's alignment |

The arena alignment is `cache_line_bytes` (64 when zero), raised to
`max_align_t` and to the protocol's alignment, so each array aligned to it
starts on a cache line. A protocol alignment that is not a power of two is
`VSR_EINVAL`. The total is rounded up to the arena alignment.
`hold_capacity` is `batch_entries + 4`, capped at `input_leases`.

The slab stride is `sizeof(struct vsr_shape_operation)` plus
`batch_entries` times `sizeof(struct vsr_shape_entry) +
sizeof(struct vsr_shape_client)`, rounded up to the arena alignment, added
with the checked helpers of `src/checked.h`; an overflow is `VSR_ELIMIT`.
The root (`src/shapes.h`) is a union of the fixed part of each operation's
graph: a message with the largest of its bodies, a reply with its membership
and result spans, a store with `VSR_MAX_STORE_CHANGES` changes and the one
hard state, checkpoint and identity a transaction may carry, an apply, a
store read, a read fence, or a snapshot task with its two checkpoints. The
root is followed by the batch records: `batch_entries` entries with their
bodies, each the larger of a command of `VSR_MAX_SPANS` spans and a
membership of `VSR_MAX_MEMBERS` members, then `batch_entries` client records
with their `VSR_MAX_SPANS` result spans. A graph carries at most one batch
at a time, so one set of batch records serves every operation. Payload bytes
take no room, since only their addresses are stored.

The protocol arena is planned by `vsr_protocol_size` (`src/protocol.c`),
whose last slice is the extension arena planned by `vsr_extension_size`.
That arena holds the `struct vsr_extension` table and then one sub-arena
each for transition, checkpoint, reads and epochs, in that order, each at
its own alignment. Its alignment is the largest of `max_align_t` and the
four modules' alignments; a module alignment that is not a power of two,
or a size that would wrap, is `VSR_ELIMIT`.

`vsr_init` checks its arguments, then zeroes the planned bytes, copies the
options and the seed membership, in a membership record, into the arena, and points
`options.seed` at the copy, so no pointer into the caller's options
survives the call. It records the caller's whole `size` as the arena's
extent, so every later overlap check covers all of the memory the caller
gave, not only the planned bytes. It threads the operation and lease free
lists, gives each operation slot its slab and hold array, sets STARTING,
and calls `vsr_protocol_init`. That installs the seed as the STEADY
configuration, sets the initial role and initializes each extension
module.

`vsr_init`'s checks run in this order. A NULL `out` is `VSR_EINVAL`. A
NULL `memory` or `options` clears `*out` and is `VSR_EINVAL`. An `out`
that lies inside the arena is `VSR_EINVAL` without anything written
through it. Every later error clears `*out` first: options inside the
arena, the planner's errors, a misaligned arena (`VSR_EINVAL`), an arena
smaller than the plan (`VSR_ELIMIT`), and a seed membership or member
array inside the arena (`VSR_EINVAL`).

### One step

`vsr_step` is `vsr_step_many` with zero or one event. `vsr_step_many`
first returns `VSR_EINVAL` without touching `update` for a NULL instance
or `update`, an uninitialized instance, a misaligned `update`, or an
`update` that overlaps the arena. Otherwise it clears `count`, `consumed`
and `flags` and sets `deadline_ns` to the current deadline. Then it
returns `VSR_EINVAL` for a zero capacity, a NULL output array, a NULL
event array with a nonzero count, misaligned arrays, array sizes that would
wrap, and arrays that overlap each other, `update` or the arena. It copies
the status, to detect changes later, and runs one loop under the work
budget. Each turn does the first of these that applies:

1. **Output.** If a RELEASE or a published operation is queued, emit one
   into the next slot of `update.ops`. If the array is full, set `MORE` and
   `OUTPUT_FULL`, return `VSR_AGAIN`, and stop.
2. **Input.** If input remains and none has been refused with `VSR_AGAIN`
   in this call, admit the next event. `VSR_AGAIN` marks the input blocked
   and the loop goes on: output and polling continue, but neither that
   event nor any later one is offered again in this call, and the call
   returns `VSR_AGAIN`. Any other error stops the loop with that result.
   Success brings the waiting flags up to date (`vsr_protocol_waiting`),
   counts the event and clears any pending relief request.
3. **Stop.** If the protocol is quiesced, or the state is FAILED, RETIRED or
   STOPPED, stop.
4. **Poll.** Call `vsr_protocol_poll` for one transition, then
   `vsr_protocol_waiting`. If the poll made none
   and a refused input asked for relief, clear the request and call
   `vsr_protocol_relieve_pressure`; if that released a readable cache pin,
   go round again. Otherwise the instance is idle and the loop stops.

After the loop, a spent budget that did not end idle or in error returns
`VSR_AGAIN` with `MORE`, unless the protocol is quiesced with no input and
no output left. `INPUT_BLOCKED` is set if an input was refused with
`VSR_AGAIN`, `MORE` if output is still queued, and `OUTPUT_FULL` if it is
and the array is full. The step then checks for STOPPED, brings the waiting
flags up to date once more, and reports the restart number of the last
normal view and its survived position. `vsr_get_status` projects the old
`restart`, `survived`, `committed` and `applied` as a tuple while a foreign
RESTORE and replay stage a new history. The working status still drives the
protocol. The step compares public status snapshots before and after the
work. It sets `STATE_CHANGED` if anything called `vsr_changed` (a change of
the waiting flags does) or if the state,
role, epoch, view, restart number, survived position, failure code or
configuration phase differs from the copy.
Last, it recomputes the deadline.

No event is admitted while output is queued, so queued output reaches the
host before the core takes more input. The relief request waits
for an idle poll
([decisions/deferred-pressure-relief](../decisions/deferred-pressure-relief.md)).
It is kept in the instance, so a request that a call leaves pending is
served by a later call's idle poll unless an admission clears it first.
Only a refusal for lack of room sets it; a protocol's `VSR_AGAIN` does
not.

`deadline()` is `VSR_NO_DEADLINE` before the first TIME, once quiesced,
and in STOPPING, RETIRED and STOPPED. Otherwise it is the protocol's
deadline: the earliest of its own timers and each extension module's.
A module counts a timer only while its poll or event handler would act on
it if it expired now
([decisions/deadline-means-work](../decisions/deadline-means-work.md)). A
call that goes on until the poll is idle has acted on every timer that had
expired, so without `MORE` or an event error it returns a deadline later
than the last TIME, or none. A TIME before that deadline, with no other
input, finds nothing to do.

### Admitting an event

`admit_event` takes one event through these checks, in order:

1. A COMPLETE must name an issued (ACTIVE) operation, found in constant
   time from its ID; unknown and repeated IDs are `VSR_EINVAL`.
2. `vsr_validate_event` (`src/validate.c`) checks the whole graph, its
   limits and that no part of it overlaps the arena, and counts its payload
   bytes.
   For a completion it also compares the result with the issued operation.
   A result that is well formed but contradicts the operation sets a
   failure code instead of an error.
3. TIME may not go backwards. After STOP, only TIME, COMPLETE, STOP, ROOM and
   CLIENT_ROOM are accepted. A lease ID already live, even one queued for release, is
   `VSR_EINVAL`.
4. An event with data takes a lease slot. A completion uses the slot its
   operation reserved; if it carries more bytes than reserved, the result
   is treated as inconsistent, with `VSR_FAILURE_INVARIANT`. A completion
   with data whose operation reserved no lease slot, or that finds no free
   slot, is an internal reservation error: the instance fails with
   `VSR_FAILURE_INVARIANT` and the call returns `VSR_EINVAL` with the
   completion unconsumed, so its operation stays issued. Other input is
   checked against the pinned-payload budget. More than the budget minus
   the progress reserve (the whole budget once stopping or terminal) is
   `VSR_ELIMIT`, since it can never fit. Too little room now is
   `VSR_AGAIN`, with a relief request. Room means more free
   unreserved lease slots than the lease reserve (one for a MESSAGE, two
   for other input), and room for the payload beside the bytes already
   pinned, the reservations and the progress reserve. An instance that is
   stopping or terminal keeps no reserve. An inconsistent result's lease is
   counted as zero bytes, since it is only ever released.

Then the event is dispatched. A completion gives back its reservation. It
then either fails the instance, with the validation's failure code or the
code `completion_failure` maps from its I/O status, or, unless the
protocol is quiesced, calls `vsr_protocol_complete`. Either way it leaves
`outstanding_ops`, its slot is recycled and its holds dropped. The first
STOP sets STOPPING, from any state, FAILED and RETIRED included, and
quiesces; a later STOP is consumed and changes nothing. TIME sets the
clock. TIME and every other event reach `vsr_protocol_event`, unless the
protocol is quiesced or the state is terminal, in which case the event is
consumed and ignored. If the protocol refuses the event, the clock and
lease are undone (invariant 2); a refused lease that the protocol retained
anyway fails the instance with `VSR_FAILURE_INVARIANT`. If it accepts,
admission drops its own reference to the event's lease: the
protocol borrowed it for the call and retained what it keeps, and a lease
nobody retained is queued for release at once.

`completion_failure` maps a non-OK status to the failure code of the
public contract ([docs/vsr-api.md](../../vsr-api.md) "Application
operations and failures"). CORRUPT from any snapshot operation is
`VSR_FAILURE_SNAPSHOT`. Otherwise, any non-OK STORE or SYNC is
`VSR_FAILURE_STORAGE`; any non-OK APPLY or INSTALL is
`VSR_FAILURE_APPLICATION`; any non-OK SNAPSHOT_SYNC but RETRY is
`VSR_FAILURE_SNAPSHOT`. LOAD fails storage on CORRUPT, FAILED or CANCELLED,
and RECLAIM on CORRUPT. REFUSED is `VSR_FAILURE_IDENTITY` for the RECOVERY
load; admission takes it as FAILED for any other operation. Every other
completion reaches the protocol, which judges it: an unexpected NOT_FOUND
from a LOAD, for one, still fences storage there.

### Building and retiring operations

An operation slot is FREE, BUILDING, READY or ACTIVE (`src/internal.h`).
The protocol and the modules mostly build one through `vsr_protocol_emit`
(`src/protocol.c`); a few builders call the same steps directly:

- `vsr_operation_acquire` takes a free slot and assigns the next ID and the
  tag. It returns NULL for a RELEASE type, when the instance is stopping,
  FAILED or STOPPED, when no slot is free, or when the completion
  reservation does not fit beside the pinned and reserved bytes. Only
  LOAD, APPLY, CAPTURE and FETCH may reserve completion bytes, and each of
  them also reserves a lease slot, so each also needs a free lease slot
  beyond those already reserved. A slot whose next ID would reach
  `UINT64_MAX` fails the instance (invariant 5). A module's deadline asks
  the same question without taking the slot (`vsr_operation_available`),
  so that a timer whose action would be refused is not reported.
- `vsr_operation_copy` (`src/owned.c`) copies the descriptor graph into
  the slot's slab, each part into the record of `src/shapes.h` that holds
  it, replacing each pointer with the address of its copy and keeping span
  data addresses as they are. It walks every operation, message, change and
  entry type. A slot that is not BUILDING, or NULL data for anything but
  SYNC and RECLAIM (whose data is always NULL), is `VSR_EINVAL`. A count
  above a cap (`VSR_MAX_MEMBERS`, `VSR_MAX_SPANS`, `VSR_MAX_STORE_CHANGES`,
  or `batch_entries` for a batch), a pointer a record cannot do without, a
  shape the copier does not know (such as an unknown type, or data on SYNC
  or RECLAIM), or a STORE that repeats a change type (PUBLISH and RESTORE
  count as one) returns `VSR_ELIMIT` and sets no output data. No graph
  within the caps can run out of room, so `vsr_protocol_emit` treats any
  copy error as `VSR_FAILURE_INVARIANT`. A refused copy may have written the
  slab, which is why an operation takes one copy.
- `vsr_operation_hold` retains one input lease the caller names as backing
  the graph's payloads, once per operation however often it is named, up
  to `hold_capacity` leases. If the holds are full or the retain fails,
  `vsr_protocol_emit` aborts the operation and reports that it issued
  nothing.
- `vsr_operation_publish` appends the slot to the ready queue. Abort
  instead recycles it at once.

Publishing a LOAD also stamps it with `now` and appends it to the list of
LOADs (`load_first`, `load_last`, linked through each slot's `load_prev` and
`load_next`), which is therefore in the order of the stamps;
`vsr_operation_oldest_load` reads the head in constant time, for
`VSR_WAITING_LOAD` ([replication.md](replication.md) "Waiting"). The first
TIME admitted is kept as `origin`, from which a cause dated before it counts.
Emitting the operation makes it ACTIVE and counts it in
`outstanding_ops`. When its completion is admitted, `recycle_operation`
gives back any reservation still held, takes a LOAD off the list of LOADs,
releases its holds, clears its ID
and data and puts the slot back on the free list.
`vsr_operation_last_id` names the most recently published operation still
queued, or zero; modules record it to match a completion to the intent it
serves.

### Leases

The lease table is a fixed array of `input_leases` slots with a free list,
a chained hash index of `input_leases` buckets keyed by the host's lease
ID, and a FIFO of leases waiting to be released. The bucket is the ID
folded with its own shifts by 16 and 32 bits, modulo `input_leases`.
`take_lease` indexes a new lease with one reference, adds its bytes to
`payload_bytes` and counts it in `outstanding_leases`.
`vsr_lease_retain` and `vsr_lease_release` move the count; the slot index
`VSR_INDEX_NONE` stands for an event without data, and both are no-ops on
it. Retaining never fails for lack of capacity. A false return means the
lease is not live, is queued for release, or its count would overflow; the
instance has then already latched `VSR_FAILURE_INVARIANT` and been
quiesced, and the caller records nothing. Releasing a lease that is not
live or has no reference latches the same failure. At zero references the
lease joins the release queue. Emitting its RELEASE frees the slot,
unindexes the ID, subtracts its bytes and leaves `outstanding_leases`.

### Failure and stop

`vsr_fail` latches the first code and, given an operation, its ID, type and
I/O status. It sets FAILED unless the instance is stopping or stopped, so a
failure during STOPPING is latched but the state stays STOPPING. Then it
quiesces. `quiesce` runs once. It calls `vsr_protocol_stop`, which stops
each extension module and releases the protocol's routes, cache pins and
results lease. It then empties the ready queue and recycles every BUILDING
or READY slot, so an unissued operation is never emitted. ACTIVE operations
drain normally: their completions are still admitted and no longer reach
the protocol, and a failing status still goes through `vsr_fail`, which
keeps the first code. `vsr_after` adds a delay to the clock. It returns
`VSR_NO_DEADLINE` before the first TIME, and fails with
`VSR_FAILURE_EXHAUSTED` if the sum would reach `UINT64_MAX`.

`maybe_stopped` runs at the end of each step and moves a stopping instance
to STOPPED once it is empty (invariant 11). `vsr_deinit` checks that state
and the two outstanding counts, then marks the instance uninitialized; it
frees nothing.

### Checked arithmetic

`vsr_size_add` and `vsr_size_mul` (`src/checked.h`) return false on
`size_t` overflow and leave `*out` unchanged. Under compilers that define
`__GNUC__`, their declarations warn when a result is ignored or `out` is
NULL. Every arena planner uses them: the core's, the protocol's, the
extension table's and each module's. The I/O layer and the client include
them too. Checks on `uint64_t` values are written inline: the planner's
payload sums fail with `VSR_ELIMIT`, and the operation generation and the
clock fail with `VSR_FAILURE_EXHAUSTED`.

### Logical equality, copies and membership lookups

`src/objects.h` and `src/objects.c` compare validated objects, and copy a
membership or an epoch into the fixed records of `src/shapes.h`, whose
pointers then aim into the copy. IDs,
request IDs, nonces and revisions compare by their fields. Blobs compare by
size, then byte by byte across span boundaries; this relies on validation,
which admits no empty span. Memberships compare by epoch, count, faults and
each member's ID and role; epochs by boundary, phase and both memberships.
A NULL membership or epoch equals only NULL. Requests compare by type, ID
and body, never by routing epoch; entries add op, epoch and view. Bodies
compare by their type: a command's blob, a reconfiguration's membership, a
CHECK_EPOCH's target epoch; NOOP bodies are always equal, and an unknown
type never is. Values compare by code and data. `vsr_member_index` is a
binary search over the sorted member IDs and returns `UINT32_MAX` when the
ID is absent, the membership is NULL or the ID is `VSR_NO_REPLICA`.
`vsr_primary` returns the full member at `view % full_count` in ID order,
the rule of [docs/protocol.md](../../protocol.md) "Authority and quorums",
or `VSR_NO_REPLICA` for a NULL membership or one with no full member.

### Extensions

`struct vsr_extension` holds one pointer per cold module. The protocol
calls the `vsr_extension_*` hooks, and each hook fans out in a fixed order:

| Hook | What it does |
| --- | --- |
| event | A MESSAGE in STARTING is consumed and ignored. Otherwise epochs, then transition, then checkpoint, then reads may claim the event; checkpoint claims the CHECKPOINT event and the CHECKPOINT message. An unclaimed event, ROOM and CLIENT_ROOM among them, goes on to the protocol's normal path. |
| poll | epochs, transition, checkpoint, reads; the first that makes a transition ends the poll |
| complete | by tag: below 512 transition, below 768 checkpoint, below 1024 epochs, otherwise reads |
| deadline | the earliest of the four modules' deadlines |
| stop | epochs, transition, reads, checkpoint |
| boot loaded | after the protocol restored the store's frontiers and configuration, transition decides whether it takes over recovery and view establishment; epochs is told too |
| boot missing | for RECOVER and JOIN only (NEW creates the store instead), transition starts discovery or recovery |
| apply allowed / ready | epochs (per entry) and transition must both allow an application batch; ready asks transition alone, before a batch is loaded |
| committed | tells epochs about each newly committed entry |
| normal | tells epochs and reads that the replica entered NORMAL |
| min sequence | the oldest store revision transition or checkpoint still needs, which bounds RECLAIM |

The protocol's poll calls the extension poll after its boot, results,
request, store and sync steps, and before its commit, commit notification,
route, apply, network, cache eviction and reclaim steps
(`src/protocol.c`).

### Map of the core

| File | Role | Design |
| --- | --- | --- |
| `src/core.c`, `src/owned.c`, `src/objects.c`, `src/checked.c`, `src/extension.c`, `src/shapes.h` | runtime, descriptor copies, equality and fixed copies, checked sizes, module table, fixed storage records | this doc |
| `src/validate.c` | validation of options and of every input graph | [validate.md](validate.md) |
| `src/protocol.c` | boot, normal replication, client table and request routes, store transactions and SYNC, log cache, APPLY, RECLAIM | [replication.md](replication.md), [log.md](log.md), [requests.md](requests.md) |
| `src/transition.c` | view change, recovery, warm-up, catch-up and state transfer, log offers | [transition.md](transition.md), [recovery.md](recovery.md), [transfer.md](transfer.md) |
| `src/checkpoint.c` | checkpoint capture, fetch, publication, installation, drop and advertisement | [checkpoint.md](checkpoint.md) |
| `src/epochs.c` | epoch handoff announcements, handoff readiness, retirement | [epochs.md](epochs.md) |
| `src/reads.c` | read barriers, probe rounds and read fences | [reads.md](reads.md) |

All of these docs are in `docs/design/core/`.

One step flows through them like this. The runtime validates an event
(`validate.c`) and admits it. `protocol.c` offers it to the modules
through `extension.c`. Epoch announcements go to `epochs.c`. View change,
recovery and transfer messages go to `transition.c`, which also drops
messages that fail its cluster, epoch, sender and view screens. Checkpoint
hints and messages go to `checkpoint.c`, and read barriers and read probes
to `reads.c`. What is left (TIME, room, client requests, and the PREPARE,
PREPARE_OK and COMMIT messages that pass those screens) is the normal path
in `protocol.c`. Each poll then lets one owner make one transition, and
each transition emits operations through the runtime. Each completion
returns to the module whose tag it carries.

## Edges

- **Validation** (`src/validate.c`, [validate.md](validate.md)). The runtime calls
  `vsr_validate_options` from the planner and `vsr_validate_event` for
  every event. The validator reports payload bytes and an inconsistent
  result's failure code, and the runtime acts on them. The runtime checks
  what validation leaves to it: operation IDs, lease uniqueness, time order
  and the stop rule.
- **Protocol** (`src/protocol.c`, [replication.md](replication.md)). The runtime calls the
  hooks declared in `src/internal.h`: size, init, event, complete, poll,
  relieve pressure, deadline and stop. The protocol and its modules call
  back to acquire, copy, hold, publish and abort operations, to read the
  last published ID, to retain and release leases, to fail, to mark a
  change and to compute deadlines. The protocol
  owns the status fields for configuration and progress. The runtime owns
  the states STOPPING, STOPPED and FAILED, and the counts of outstanding
  operations and leases.
- **Modules** ([transition.md](transition.md), [checkpoint.md](checkpoint.md), [epochs.md](epochs.md), [reads.md](reads.md)).
  They reach the runtime through `src/internal.h`, the protocol's state
  through `src/protocol.h`, and each other through their own headers. The
  protocol reaches them through the extension hooks, and calls
  `vsr_epochs_ready` directly to gate a CHECK_EPOCH reply.
- **Client** (`src/client/client.c`, [client.md](../client.md)) uses `src/objects.h` and
  `src/checked.h`.
- **I/O layer** (`docs/design/io/`) uses `src/checked.h` and drives the
  core only through `include/vsr.h`.
- **Test harness** (`tests/lib/io_world.c`, [harnesses.md](../harnesses.md)) reads the
  operation slots through `src/internal.h` to print them when a test fails.

## Failure handling

- An argument or event the contract rejects returns `VSR_EINVAL` or
  `VSR_ELIMIT` with `consumed` at that event. Accepted events and emitted
  operations stand.
- Temporary lack of room returns `VSR_AGAIN` with `INPUT_BLOCKED`. It never
  fails the instance.
- An I/O failure, or a well-formed completion that contradicts its
  operation, latches a failure and quiesces the instance (invariant 10);
  the completion is consumed.
- An internal inconsistency fails with `VSR_FAILURE_INVARIANT`: retaining
  a lease that is not live or would overflow, releasing one that is not
  live or has no reference, a refused event whose lease the protocol
  retained, publishing or aborting a slot that is not BUILDING, an
  internal graph the slab cannot copy, or a completion with data whose
  operation reserved no lease slot. That last one also returns
  `VSR_EINVAL` with the completion unconsumed; its operation stays issued,
  so the instance cannot reach STOPPED.
- An exhausted operation ID generation or clock fails with
  `VSR_FAILURE_EXHAUSTED` (invariant 14).
- After a failure, the instance consumes well-formed events without
  protocol work, admits completions, emits RELEASEs, and accepts STOP,
  which moves it to STOPPING with the failure still latched.

## Tests

- `tests/unit/runtime.c` drives the runtime against a protocol double:
  layout and init, the exact prefix and time order, pin lifetime and fresh
  IDs, backpressure under one work unit, completion reservations, fatal
  failure, inconsistent completions, whether an operation is available, and
  pins kept across STOP.
- `tests/unit/layout.c` pins the planner's argument contract at every limit
  boundary, its alignment, and `vsr_init`'s argument checks.
- `tests/unit/descriptors.c` builds graphs of the configured maximum
  shape, copies them through `src/owned.c` and checks the copies, oversized
  graphs and logical equality.
- `tests/unit/objects.c` checks blob equality across span boundaries,
  membership and request equality, membership lookup and primary
  selection.
- `tests/unit/checked.c` and `tests/fuzzy/checked.c` check the overflow
  boundaries of the size helpers.
- `tests/integration/api_contract.c` checks the driver-facing contract
  through `vsr_step_many` with hand-built events: arguments, output
  capacity, ownership, backpressure, stop and the failure latch.
- `tests/integration/lifecycle.c` checks STOP with each operation type
  pending, every operation type against every failure status, completion
  validation, crashes at append and snapshot boundaries, STOP under
  saturation, and a snapshot FETCH that completes after discovery has
  abandoned its offer, whose graphs stay pinned until that completion.
- `tests/integration/failures.c` checks the failure table and the load
  rules through ordinary protocol work.
- `tests/integration/header.c` compiles `include/vsr.h`, included twice,
  with the other public headers and the I/O layer's private headers, and
  no library linked; on 64-bit pointers it pins the sizes of the public
  records (events, operations and updates at 32 bytes, messages, entries
  and client records at 64, and more).
- `tests/regression/pressure_reload.c` reproduces the relief livelock;
  `tests/regression/api_init_out.c` checks that `vsr_init` clears `out`
  when the options overlap the arena.

## Known limits

- Accessibility and acyclicity of caller pointers cannot be checked; the
  overlap checks compare address ranges only. `vsr_get_status` checks
  nothing, and a reentrant or unsynchronized call is not detected.
- `vsr_init` cannot tell that the arena already holds a live instance; the
  contract forbids reinitializing one.
- Relief releases at most one cache pin per step call, and only when the
  poll is idle.
- A REQUEST the core refuses at admission (`VSR_EINVAL` or `VSR_ELIMIT`)
  gets no REPLY; the host can only drop it and release its buffers
  (open/engine-refused-request-no-reply).
- The event set has no planned primary handoff, so a primary that is about
  to stop leaves its group to wait out the view timeout. No logged request
  retires a client incarnation (open/core-primary-handoff-event,
  open/core-retire-client-incarnation).
