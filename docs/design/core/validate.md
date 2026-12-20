# Validation

Covers: `src/validate.c`, `src/validate.h`
Contract: `include/vsr.h`; docs/design/model.md "Memory, scheduling, and failure"; docs/protocol.md "Authority and quorums", "Checkpoints and immutable offers"; docs/vsr-api.md "Initialization", "Driving the core", "Indexed storage", "Application operations and failures"; docs/vsr-api-ownership.md
Tests: `tests/unit/validate.c`, `tests/fuzzy/validation.c`, `tests/unit/descriptors.c`, `tests/unit/layout.c`, `tests/integration/api_contract.c`

## Purpose

Validation decides, before the core touches an input, whether the input is
well formed. It walks the options given to `vsr_layout` and `vsr_init`, and
the whole object graph of each event given to `vsr_step_many`, and answers
one of three things:

- the input is well formed;
- the input is malformed, `VSR_EINVAL`, or exceeds a limit, `VSR_ELIMIT`,
  and the caller leaves it unconsumed;
- a completion is well formed but contradicts the operation it completes or
  the storage model, and the caller consumes it and fences the instance.

It also measures the logical payload bytes a graph holds, which admission
charges against `pinned_payload_bytes`, and, for a completion, against the
bytes its operation reserved.

The rules it enforces are the public contract: the header comment and the
field comments of [`include/vsr.h`](../../../include/vsr.h), the
[adapter reference](../../vsr-api.md) and the log bounds of the
[protocol contract](../../protocol.md#checkpoints-and-immutable-offers).
This doc does not repeat them; it says how the code checks them, where, and
why it is shaped as it is.

Validation is pure. It checks shape, domains and limits of one graph, and,
for a completion, the graph's agreement with the operation it completes; it
reads no other state. Whether an input applies to the replica's current
state (its
view, epoch, outstanding rounds, lease uniqueness, time order) is checked by
its callers and by the protocol, not here.

## Invariants

They are numbered V1 to V10 so that tests and comments can cite them.

1. **V1, read only.** No function writes to its input, reads a payload
   byte, or keeps an input pointer. Its only effects are its return value
   and the two output fields of `struct vsr_validation`: `payload_bytes`
   and `failure_code`.
2. **V2, address before access.** Every typed input object is checked
   by `object()` before it is dereferenced: non-NULL, aligned to its type, its
   range does not wrap the address space, and, when the context names an
   arena, it does not overlap the arena. An array is NULL exactly when its
   count is zero. Every span's bytes get the same range and arena check,
   with alignment 1.
3. **V3, bounded walk.** Every count is checked against its configured
   limit, its compile-time cap or the issued operation's maximum, before its
   array is walked: members (`VSR_MAX_MEMBERS`), spans (`VSR_MAX_SPANS`),
   batch entries, loaded items and applied results. The work of one
   validation is therefore bounded by the limits and the caps, whatever the
   input claims.
4. **V4, payload per occurrence.** `payload_bytes` grows by each blob's size
   each time a blob is reached, so a blob reached twice counts twice. The
   sum is overflow-checked and returns `VSR_ELIMIT` before it would wrap.
5. **V5, byte budgets.** Each blob fits its per-object limit
   (`command_bytes`, `result_bytes` or `manifest_bytes`); the blobs of one
   message fit `message_bytes`; the blobs of one LOAD result fit the read's
   `max_bytes`.
6. **V6, error classes.** A bad pointer, a nonzero reserved field or flag,
   an unknown enum value, a zero where a nonzero value is required, a
   counter equal to `UINT64_MAX`, or a broken structural rule returns
   `VSR_EINVAL`. A count or size above a configured limit, a compile-time cap
   or an issued maximum, a fetch's `max_bytes` below its floor, a broken cross-limit rule
   of the options, or an overflowing size or sum returns `VSR_ELIMIT`.
7. **V7, inconsistency is latched, not returned.** Only the checks of
   completion data set `failure_code`: LOAD results, including
   `vsr_validate_recovered`, set `VSR_FAILURE_STORAGE`; APPLY results
   `VSR_FAILURE_APPLICATION`; CAPTURE and FETCH checkpoints
   `VSR_FAILURE_SNAPSHOT`. Setting it does not stop the walk: the rest of
   the graph is still validated, and any shape or limit error found later
   is returned instead. The one exception is a LOAD RECOVERY result whose
   count is not one, which latches without walking its items; the core
   issues that read with `max_count` 1, so a larger count is `VSR_ELIMIT`
   first and only an empty result, with no items, gets there. The first
   code latched in a context is kept.
8. **V8, inconsistency outside a completion is malformed.** The same
   consistency rules applied to a peer's message or through
   `vsr_validate_checkpoint` return `VSR_EINVAL`: a peer cannot fence a
   replica by sending inconsistent log bounds.
9. **V9, requests versus entries.** A client request is checked without
   binding its body to its routing epoch. A logged entry binds a
   RECONFIGURE body to the entry's epoch plus one and a CHECK_EPOCH target
   to at most the entry's epoch. NOOP is valid only as a logged entry, with
   a zero request ID and a NULL body.
10. **V10, boundary ahead of history.** Only recovered hard state may hold
    an epoch boundary above its committed position. This is allowed in
    `VSR_HARD_RECOVERING`, `VSR_HARD_TRANSITIONING` or `VSR_HARD_RETIRED` with
    phase `VSR_EPOCH_TRANSFERRING`. It is also allowed in `VSR_HARD_RECOVERING`
    in any phase when `view` names a later restart number than `last_normal_view`:
    a foreign RESTORE may reset working commitment below the boundary even in
    STEADY. A log state in a message must still cover its epoch boundary.

## How it works

### The context

`struct vsr_validation` carries the inputs and outputs of one walk:

- `limits`, already valid;
- `arena` and `arena_size`, the memory no input may overlap, or a zero size
  for none;
- `payload_bytes`, the running total of V4, starting at zero;
- `failure_code`, the latch of V7, starting at `VSR_FAILURE_NONE`.

A caller makes a fresh context for each input graph. The functions return
through `TRY`, which passes the first non-OK result straight up, so a walk
stops at its first error. On error the caller discards both outputs.

### Address checks

`object()` cannot prove that memory is readable; accessibility and
acyclicity stay caller preconditions, as `include/vsr.h` states. What it can
check is the address arithmetic: a NULL or misaligned pointer, a range that
wraps, and any overlap with the arena. The overlap test treats both ranges
as half-open, so an input that ends exactly where the arena begins is legal.
A context with an arena size but a NULL arena, or with an arena range that
wraps the address space, rejects every object.
`array()` and `counted()` add the count rules: a zero count needs a NULL
pointer. `array()` takes the element size and makes a count whose byte size
overflows `size_t` `VSR_ELIMIT`. `counted()` takes the byte size of a member
or span array, which `src/shapes.h` computes from a count already checked
against its cap.

### What each entry point checks

| Function | Checks |
| --- | --- |
| `vsr_validate_options` | IDs, enums, timers, `checkpoint_interval` and `cache_line_bytes`; every limit positive; the cross-limit sums and products; the seed membership; the start mode against seed membership and `join_role` |
| `vsr_validate_membership` | epoch a counter; `count` positive and at most `VSR_MAX_MEMBERS`; `2 * faults + 1 <= count`; members sorted by strictly increasing nonzero ID, each FULL or WITNESS with zero `reserved`; more FULL members than `faults` |
| `vsr_validate_epoch` | `reserved`, phase, boundary; the current membership; epoch 0 is STEADY with no predecessor and boundary 0; a later epoch has a nonzero boundary and a valid predecessor numbered one less |
| `vsr_validate_blob` | `reserved`; count zero exactly when size zero; span count within `VSR_MAX_SPANS` and size within the limit its caller passes; every span nonzero and in range; span sizes sum to `size` |
| `vsr_validate_request` | `reserved`, routing epoch a counter, then the body (below) as a client request |
| `vsr_validate_entry` | `reserved`; `op`, `epoch` and `view` counters with `op` nonzero; then the body as a logged entry |
| `vsr_validate_entries` | `reserved`; count within `batch_entries`; each entry; ops consecutive |
| `vsr_validate_checkpoint` | ID present; `op` and `view` counters; the epoch; the epoch boundary not above `op`; a zero `op` has a zero view; the manifest within `manifest_bytes` |
| `vsr_validate_message` | the envelope (cluster, sender, counters, zero flags), the body by type, and the message's payload within `message_bytes` |
| `vsr_validate_recovered` | the store identity and hard state domains, the hard state's epoch, and the recovered log bounds |
| `vsr_validate_event` | the envelope (data paired with a lease, status only on COMPLETE) and the data by event type |

Each function checks an object's address before its fields, and a count
against its limit before the array it counts; a byte total over walked
blobs (a message's, a LOAD result's) is checked after the walk. A
membership with valid `epoch`, `count` and `faults` but a count above
`VSR_MAX_MEMBERS` is therefore `VSR_ELIMIT` before any member is read, and a
blob with a count above `VSR_MAX_SPANS` before any span is.

The message bodies follow the type comments of `enum vsr_message_type`:

- PREPARE carries a nonempty batch whose last op is the message number and
  whose `committed` is not above it.
- PREPARE_OK, COMMIT and EPOCH_STARTED carry no body; EPOCH_STARTED has a
  nonzero number.
- START_VIEW_CHANGE carries a nonce, number zero.
- DO_VIEW_CHANGE carries a nonce and a log state, never absent, whose last op
  is the message number.
- START_VIEW carries a log state whose last op is the message number.
- RECOVERY carries a nonce and no state, number zero. RECOVERY_RESPONSE
  carries a nonce and either no state, with any number, or a log state whose
  last op is the number.
- GET_STATE and GET_LOG carry a fetch, number zero: a nonce, zero
  `reserved`, and nonzero `max_entries` and `max_bytes`. Only GET_STATE may
  be a discovery fetch: an empty revision (no incarnation, sequence zero)
  and an empty `first = end = 0` range. A range fetch names a present
  revision and `1 <= first <= end`, `first` below `UINT64_MAX`; a revision
  that is neither empty nor present is `VSR_EINVAL`. Both bound
  `max_entries` by `batch_entries` and `max_bytes` between
  `command_bytes + manifest_bytes` and `message_bytes` (`VSR_ELIMIT`).
- NEW_STATE, LOG and STATE_UNAVAILABLE share one chunk shape: a nonce, a log
  state whose last op is the number, and `first <= next`. STATE_UNAVAILABLE
  and discovery replies (`first == 0`) carry no entries and an empty range;
  LOG is never a discovery reply. Otherwise the range lies inside the log
  state and the entries fill exactly `[first, next)`.
- START_EPOCH and NEW_EPOCH carry an epoch whose boundary is the number.
- CHECKPOINT carries a checkpoint whose op is the number.
- READ_PROBE and READ_ACK carry a nonce.
- RESTART_CALL carries a nonce, a ballot (zero or a view of a nonzero
  restart number), an epoch, and a `gone` mask with no bits outside its
  current membership. The leader is zero or a FULL member of that group.
  Only `VSR_RESTART_LOSSY` is allowed in its flags. The number is zero.
- RESTART_ANSWER carries a nonce, a hold that is either an all-zero nonce
  or a valid nonce, a promise in the same domain as a ballot, known
  STUCK/LOST flags and zero `reserved`. The number is zero. Its optional
  log state has no entries; when partial, `log_end == committed + 1`.

An unknown message type is `VSR_EINVAL`. The `message_bytes` bound counts
only the blob bytes the message itself adds to the context.

A nonce has a present incarnation and a counter that is neither zero nor
`UINT64_MAX`; a present revision has the same rule for its sequence. The
other events carry the IDs and data their type comments in
`enum vsr_event_type` give: TIME a time below `UINT64_MAX` and no data;
MESSAGE ID zero; REQUEST, CLIENT_QUERY and READ a nonzero ID, with a
present client ID for CLIENT_QUERY, and a `min_op` below `UINT64_MAX`, a
known consistency and `restart <= VSR_MAX_RESTART` for READ. RESTART has
ID zero and a `vsr_restart_order` with at most `VSR_MAX_MEMBERS` strictly
increasing nonzero IDs, zero unused IDs and only the `VSR_RESTART_LOSSY`
flag allowed. CHECKPOINT and STOP have ID zero and no data; ROOM and
CLIENT_ROOM have any ID and no data. A READ's `deadline_ns` takes any value.
An unknown event type is `VSR_EINVAL`.

### Request bodies and logged entries

`request_body()` serves both requests and entries; its `logged` flag
separates them (V9). For a client request, a RECONFIGURE whose epoch does
not follow the routing epoch, or a CHECK_EPOCH whose target is beyond it, is
well formed: the protocol answers it with an ordinary reply, and the client
may retry it after a redirect changes only its routing epoch. A logged
entry has no routing epoch, so its body must agree with the epoch it is
logged in. See decisions/request-epoch-is-routing.

A COMMAND body is a blob within `command_bytes`. A RECONFIGURE body is a
membership. A CHECK_EPOCH body is a target epoch below `UINT64_MAX`. Any
non-NOOP body needs a present client ID and a request number that is
neither zero nor `UINT64_MAX`; an unknown type is `VSR_EINVAL`.

### Log bounds

`log_bounds()` checks the retained range, committed position and optional
checkpoint of the protocol contract's
[log offers](../../protocol.md#checkpoints-and-immutable-offers). It is
shared by log states in messages and by recovered state, and takes the
failure code to latch. Values outside their domain (a zero `log_begin` or
`log_end`, a `UINT64_MAX` `log_begin` or `committed`) are always
`VSR_EINVAL`, and so is a checkpoint with a broken shape. A range that
breaks the ordering rules (`log_begin <= log_end`, `committed < log_end`,
`log_begin <= committed + 1`), a missing checkpoint when `log_begin > 1`, a
checkpoint outside the range (it needs `op <= committed` and
`log_begin <= op + 1 <= log_end`), or a checkpoint whose own rules fail
(its epoch boundary above its op, or a nonzero view at op zero) goes
through `inconsistent()`: with
`VSR_FAILURE_NONE`, for a message, that returns `VSR_EINVAL` (V8); with
`VSR_FAILURE_STORAGE`, for recovered state, it latches and continues (V7).

A message's log state also requires a present revision, a `view` below
`UINT64_MAX`, `last_normal_view <= view`, the epoch boundary within
`committed` (V10),
a checkpoint whose epoch is not later than the state's, and entries inside
`[log_begin, log_end)`. It requires `partial` to be 0 or 1, `survived` to be
less than `log_end`, and `origin` below the restart number of the last
normal view (or both `origin` and `survived` zero). Only RESTART_ANSWER
requires a partial offer to end at `committed + 1`.

Recovered state checks the same bounds and adds the hard-state rules of
`struct vsr_hard_state` and the adapter reference's "Initialization":
`last_normal_view <= view`, equality in NORMAL, the boundary within
`committed` except in the nonvoting cases of V10, and a checkpoint epoch
not later than the hard state's. It checks the restart report (`survived`
and `origin`) as for a log state. Each of these inconsistencies latches
`VSR_FAILURE_STORAGE`. Identity and domain errors (a zero cluster or
replica, an unknown durability, a nonzero identity `reserved`, a zero or
`UINT64_MAX` sequence, a `UINT64_MAX` view or last normal view, an unknown
hard state, role or `recovery_owed`, a `partial` above 1, a `promised` outside
the ballot domain, a nonzero hard-state `reserved`) are `VSR_EINVAL`. A
recovery can be owed in any hard state, role or phase. The disk store checks
the restart fields and report when indexing a transaction or installing a
start header; only the store compares `promised` against a prior revision. A role of
`VSR_MEMBER_NONE` is rejected; the protocol never persists a role this
check rejects
([Restart and persistence](../../protocol.md#restart-and-persistence)).

### Completions

`vsr_validate_event` passes a COMPLETE to `complete()` with the outstanding
operation its caller found by ID. `complete()` checks that there is such an
operation, that the IDs agree and are nonzero, that the status is a known
`enum vsr_io_status`, and that the operation is not RELEASE, which has no
completion; any of these failing is `VSR_EINVAL`. A non-OK completion
carries no data. A successful one carries data only for LOAD, APPLY,
CAPTURE and FETCH, as
[Application operations and failures](../../vsr-api.md#application-operations-and-failures)
lists; every other operation's success has NULL data. A LOAD or APPLY whose
issued operation has no data is `VSR_EINVAL`; a CAPTURE or FETCH whose
task or template is missing latches instead (below).

Each data-carrying completion is checked twice over: its shape, with the
errors of V6, and its agreement with the issued operation, with a latched
failure (V7). See decisions/validation-latches-inconsistency.

| Operation | Shape errors | Latched inconsistency |
| --- | --- | --- |
| LOAD | `reserved`; items NULL exactly when count is zero; sequence a counter; count above `max_count` (`VSR_ELIMIT`); for LOG, count above `batch_entries` (`VSR_ELIMIT`); for CLIENT and REQUEST, count above one (`VSR_EINVAL`, though the core issues these reads with `max_count` 1, so `VSR_ELIMIT` comes first); each item's own shape (a recovered state, a logged entry, or a client record: request ID, nonzero `op` below `UINT64_MAX`, and a result value within `result_bytes`); payload above `max_bytes` (`VSR_ELIMIT`) | STORAGE: sequence not the read's (except RECOVERY, which must instead match the recovered sequence); `next` nonzero outside LOG; RECOVERY count not one (items not walked, V7); LOG `next` outside `[first, end]` or not `first + count`, or an empty result for a nonempty range; LOG entry ops not consecutive from `first`; a CLIENT record or REQUEST entry for another client; the recovered-state rules above |
| APPLY | `reserved`; count above `batch_entries` (`VSR_ELIMIT`); each result's shape and `result_bytes` | APPLICATION: count differs from the batch; a control entry's result has a nonzero code or data |
| CAPTURE, FETCH | the checkpoint's shape | SNAPSHOT: the checkpoint's epoch boundary above its op or a nonzero view at op zero; a missing task or template; op differing from the task's, or op, view or epoch differing from the template's (compared by value, not address); for FETCH, a different snapshot ID |

The epoch comparison, `epoch_equal()`, compares boundary, phase and each
membership's epoch, count, faults and member IDs and roles, so a result
that copies the template's descriptors into adapter memory, as the adapter
reference requires, is consistent. CAPTURE returns a fresh ID, so its ID is
not compared; manifests are local and never compared.

### Options

`vsr_validate_options` runs with a zeroed context and no arena: `vsr_layout`
has no arena, and `vsr_init` checks overlap with its arena itself (see
Edges). It sets `limits` to the options' own limits once the options
pointer passes its address check. The per-field domains (`VSR_EINVAL`) are:
a present cluster and incarnation, a nonzero replica, zero `reserved`, a
known start mode and durability, nonzero `heartbeat_ns`, `retry_ns` and
`transfer_timeout_ns`, `view_timeout_ns` above `heartbeat_ns`, every
`*_ns` option and `checkpoint_interval` below `UINT64_MAX` (a zero
interval and a zero batch delay are valid), a `cache_line_bytes` of zero or
a power of two, and every limit in `struct vsr_limits` positive. Then it
checks these cross-limit rules (`VSR_ELIMIT`):
`batch_entries <= log_cache_entries`;
`command_bytes + manifest_bytes` and `batch_entries * result_bytes` do not
overflow; `message_bytes` holds one command and one manifest; and
`pinned_payload_bytes` holds a command, a manifest and a result. That last
bound is a floor; the arena planner in `src/core.c` checks the full
progress minimum afterwards.

Last it validates the seed as a membership, against `VSR_MAX_MEMBERS`,
and checks the start mode against it (`VSR_EINVAL`). No option names a member
or span count.
The start mode rules: NEW needs a replica in an epoch-0 seed and
`join_role` NONE; JOIN needs a replica absent from the seed and `join_role`
FULL or WITNESS; RECOVER accepts a replica in the seed or absent from it,
and `join_role` NONE, FULL or WITNESS, the role a restarted learner without a
surviving store warms up as.

## Edges

- **`src/core.c`, admission** ([docs/design/core/overview.md](overview.md)). For each
  event of `vsr_step_many` (and so `vsr_step`), `admit_event()` first finds
  a COMPLETE's operation by ID (an unknown ID is `VSR_EINVAL` before any
  walk), then calls `vsr_validate_event` with a fresh context whose arena is
  the instance's whole arena. Only after validation succeeds does it check
  that a RESTART order does not name this replica, time order, the STOPPING
  filter and lease uniqueness, then charge
  `payload_bytes` against the pinned budget or the operation's reserved
  completion bytes. A blocked event (`VSR_AGAIN`) stays unconsumed and is
  validated again when retried.
- **`src/core.c`, latched failure.** When `failure_code` is set, admission
  takes the event's lease with a zero byte charge, fences the instance with
  that code through `vsr_fail()` instead of calling the protocol's
  completion handler, and releases the lease. Admission itself sets
  `VSR_FAILURE_INVARIANT` in the context when a consistent result exceeds
  its operation's reserved bytes; that check is the core's, not this
  file's.
- **`src/core.c`, layout.** `plan_arena()` calls `vsr_validate_options` first,
  for both `vsr_layout` and `vsr_init`. `vsr_init` checks the overlap of
  the options and the seed with the arena itself, since validation of
  options runs without an arena.
- **`src/client/client.c`** ([docs/design/client.md](../client.md)). The client calls
  `vsr_validate_membership` on its seed and on the memberships it learns,
  with a context whose limits are all zero, and compares the count of a
  valid one with its own member capacity: `VSR_ELIMIT` above the capacity.
  It calls `vsr_validate_request` with the same zero limits, except for an
  unbounded `command_bytes`, on the bodies its caller passes, under the
  lane's incarnation as client ID, request number 1 and routing epoch zero,
  and turns any refusal into `VSR_EINVAL`: a body above `VSR_MAX_SPANS` or
  `VSR_MAX_MEMBERS` is refused like a malformed one. Once the client has its
  memory, that memory is the arena. It relies on the check order above: a
  reply's membership above its capacity is `VSR_ELIMIT` only when it passes
  validation, which refuses one above `VSR_MAX_MEMBERS`; that one is
  malformed.
- **`src/protocol.c` and the rest of the core.** They receive only graphs
  that passed validation. Applicability (view, epoch, sender, round) stays
  theirs, as the protocol contract's
  [Authority and quorums](../../protocol.md#authority-and-quorums) says,
  and so does comparing recovered identity with the options.

## Failure handling

Validation never fails the instance itself. It reports in two ways:

- **A return code.** `VSR_EINVAL` or `VSR_ELIMIT` reaches the adapter as
  the result of `vsr_step_many`, with `consumed` pointing at the event. The
  event transfers nothing and changes nothing; the adapter corrects or
  replaces it, as the adapter reference's
  [Driving the core](../../vsr-api.md#driving-the-core) section and its
  [Ownership](../../vsr-api-ownership.md) page describe. `vsr_layout` and `vsr_init` return the code unchanged.
- **A latched failure.** `failure_code` makes the core consume the
  completion and fence with that code, as above.

Return codes take precedence over the latch: a completion that is both
inconsistent and malformed is rejected unconsumed, so an adapter bug in a
graph is never hidden behind a fence.

## Tests

- `tests/unit/validate.c` drives each entry point on a small fixture graph:
  options and their cross-limit bounds, membership and epoch rules, blob
  accounting (including a blob counted twice), arena exclusion at every
  level of a request graph, request versus entry bodies, every message
  type, log bounds, event envelopes, each completion's shape errors against
  its latched inconsistencies, and the transferring exemption of V10.
  `test_restart_messages`, `test_restart_order` and `test_hard_restart_fields`
  pin the restart message, event and recovered-state checks.
- `tests/fuzzy/validation.c` feeds fuzzed counts and fields to the blob,
  request, entries and message validators over real backing arrays; it
  relies on V3, since a count larger than a backing array also exceeds
  `VSR_MAX_MEMBERS` or `VSR_MAX_SPANS`.
- `tests/unit/descriptors.c` (`capture_epoch_consistency`) checks that a
  CAPTURE result equal by value to its template is consistent at other
  addresses and that each way its epoch can differ latches
  `VSR_FAILURE_SNAPSHOT`.
- `tests/unit/descriptors.c` (`graphs_past_caps`) and `tests/unit/validate.c`
  (`test_caps`) check that a membership of `VSR_MAX_MEMBERS` members and a
  blob of `VSR_MAX_SPANS` spans pass and one more of either is
  `VSR_ELIMIT`.
- `tests/unit/layout.c` checks options validation through `vsr_layout` and
  `vsr_init` at the limit boundaries.
- `tests/integration/api_contract.c` checks the public behaviour end to
  end: malformed event envelopes return `VSR_EINVAL` and stay unconsumed
  (`test_prefix_and_time`), an input graph in read-only pages is accepted
  (`test_readonly_graphs`, V1), and an APPLY with the wrong result count is
  consumed and fences with `VSR_FAILURE_APPLICATION`
  (`test_inconsistent_apply`).

## Known limits

- Accessibility and acyclicity of an input graph are not checked; a graph
  that breaks them is a programming error, as `include/vsr.h` states.
- Through the I/O host, a REQUEST that validation rejects is dropped with
  its lease released and no reply, so its caller cannot tell it from a
  request still in flight (open/engine-refused-request-no-reply). That
  behaviour belongs to the engine in `src/io/`, not to this file.
