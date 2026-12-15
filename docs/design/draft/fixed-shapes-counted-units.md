# Fixed descriptor shapes and counted payload units

Status: open questions settled, not started. A milestone of two goals, goal 1
then goal 3, each built on its own branch. Goal 2 is deferred (see
"Decisions"). Scope: fixed descriptor shapes, and an I/O slab pool sized from
the core's lease counts. The wire format, the store format, the runtime counts
and the core's byte budget stay as they are.

## What this is for

Neither the core nor the I/O host allocates; every region is sized upfront
from limits. Three things make those sizes hard to compute and to trust:

- Descriptors are nested pointer graphs whose fan-out (members per
  membership, spans per blob) is a runtime limit. Their worst-case sizes are
  re-derived by hand in at least five files.
- The I/O host's real payload memory is slabs. Nothing ties the slab pool to
  the number of leases the core may hold, so receiving can stall.
- The core budgets payload in bytes, with four interacting quantities
  (`pinned_payload_bytes`, per-lease bytes, per-operation completion
  reservations, a standing progress reserve) and a minimum-budget formula.
  Three of the twenty regression tests are progress failures at that
  minimum. This is goal 2's subject, deferred.

After this milestone:

- Every descriptor is a fixed-size record. Each region is
  `count x sizeof(record)`, with counts from `vsr_limits`.
- The I/O host's slab pool is sized from the core's lease counts, so the core
  cannot hold more slabs than the pool can spare.

After goal 2, if it is taken up later:

- The payload budget is a count of leases. Progress reserves are counts of
  leases and operation slots.

This follows TigerBeetle's idea of few unit sizes with bounds that are counts.
It does not adopt TigerBeetle's single wire/memory/disk format, its fixed log
slots or its compile-time configuration (see "Considered and not chosen").

## Decisions

Settled on 2026-12-13 by the owner.

1. Goal 2 is deferred. The core keeps its byte budget, `pinned_payload_bytes`
   and the minimum-budget formula in this milestone. Goals 1 and 3 must not
   depend on goal 2. Its section below is kept as the plan for later.
2. `members` and `spans_per_blob` leave `struct vsr_limits`. The compile-time
   caps are the only bound: one notion per bound, and arrays become inline.
3. The caps are `VSR_MAX_MEMBERS 16u` and `VSR_MAX_SPANS 8u`. That is up to
   f = 7, and covers every test (at most 9 members and 8 spans).
4. One shared `input_leases` count, no per-kind counts. Goal 3's slab rule
   counts it per replica.
5. Goal 3 enforces the slab rule at `vsr_io_attach`, against the replicas
   attached so far, rather than as a new engine-wide limit.
6. Goal 3 decides from its own test what replaces the tail-ring byte term,
   preferring a hot window if pin spans cannot be bounded simply.
7. Goal 3's stall test stays inside goal 3. It is not a separate goal.
8. Greenfield: no backward-compatibility code of any form. Removed fields go
   outright, with no aliases, deprecated fields, shims, migration code or
   version bumps (`VSR_API_VERSION` stays 1). Callers and tests are updated,
   not adapted. Decoders and validation reject counts above the caps. The
   wire and store formats stay byte-identical only because this work does
   not need to change them; the byte-identical vector check proves the
   refactor and is not a compatibility promise.

## What changes

- `include/vsr.h` gains `VSR_MAX_MEMBERS` and `VSR_MAX_SPANS`, compile-time
  caps like the existing `VSR_MAX_STORE_CHANGES`. `struct vsr_limits` loses
  `members` and `spans_per_blob`.
- The core copies operation descriptors into typed fixed records instead of a
  bump region with a hand-computed stride.
- The I/O host computes shape maxima from the same records. Its slab rule
  counts the core's leases. The tail-ring rule's byte term is reviewed and
  may be replaced (goal 3 step 3).

## What does not change

- Frames and store records stay byte-identical. Encoders and decoders keep
  their logic; only the way their maxima are computed, and the cap their
  counts are checked against, change.
- The large counts stay runtime limits: `operations`, `input_leases`,
  `pending_requests`, `pending_reads`, `transfers`, `log_cache_entries`,
  `client_cache_entries`, `batch_entries` and `work_per_step`.
- The per-object byte limits `command_bytes`, `result_bytes`,
  `manifest_bytes` and `message_bytes` stay. They remain shape limits that
  validation checks.
- The core's byte budget: `pinned_payload_bytes`, admission, completion
  reservations, the progress reserve and `plan_arena`'s minimum (goal 2,
  deferred).
- Lease and pin lifetimes, zero-copy payload paths and the protocol itself.
- `vsr_store_read.max_bytes` and `vsr_fetch.max_bytes`.

## Where the calculations are today

- Graph worst cases (goal 1): `src/core.c` `metadata_size`; `src/io/codec.c`
  `epoch_graph_max`, `entry_graph_max`, `checkpoint_graph_max`, their wire
  twins `*_wire_max`, and the aggregates `vsr_io_codec_message_region`,
  `_load_region`, `_frame_limit`, `_record_limit`, `_segment_limit`;
  `src/io/store.c` `epoch_bytes` and `state_bytes`; `src/io/snapshot.c`
  `region_bytes`; `src/transition.c` `transition_plan` (`members * 4` and
  `spans_per_blob` per offer).
- Byte budget (goal 2, deferred): `src/core.c` `plan_arena` (minimum
  formula), `vsr_operation_acquire`, `admit_event`; `src/protocol.c`
  `vsr_protocol_available_bytes` and its uses in `vsr_protocol_load_log`,
  `apply_poll` and the cache relief at the end of the poll;
  `src/transition.c` `server_poll`, `fetch_budget`, `target_load`;
  `src/checkpoint.c` `maintenance_capacity`; `src/validate.c` option checks.
- Tail ring (goal 3): `src/io/store.c` `vsr_io_store_check` (decision 69's
  ring rule, which adds `pinned_payload_bytes`) and `pin_floor`.

## Goal 1: fixed descriptor shapes

Work:

1. Caps and limits:
   - Add `#define VSR_MAX_MEMBERS 16u` and `#define VSR_MAX_SPANS 8u` to
     `include/vsr.h`. Remove `members` and `spans_per_blob` from
     `struct vsr_limits`.
   - `src/validate.c` checks membership and span counts against the caps
     (today it reads `limits->members` and `limits->spans_per_blob`, and its
     option check requires both to be nonzero).
   - `src/io/codec.c` decoders check membership counts against
     `VSR_MAX_MEMBERS` instead of `limits->members` (the walker and the
     membership decoder).
   - `src/client/client.c`: `check_body` sets both limits to `UINT32_MAX`
     today, so the client accepts any span count. With the caps,
     `vsr_client_begin` rejects a body above either cap with `EINVAL`.
     `check_membership` passes the client's `members` capacity through
     `limits.members`; it needs another path, for example a capacity check in
     the client itself. `vsr_client_options.members` stays the client's own
     capacity, and `vsr_client_layout` rejects a value above
     `VSR_MAX_MEMBERS` with `EINVAL`, like its other option checks.
   - Every test, harness and benchmark that sets the two fields drops them:
     `tests/lib/memory_cluster.c`, `tests/lib/io_world.c` (`IOW_MEMBERS`),
     `tests/benchmark/core.c`, `tests/regression/api_init_out.c`,
     `tests/integration/api_contract.c` and `capture.c`, and
     `tests/unit/layout.c`, `runtime.c`, `validate.c`, `descriptors.c`,
     `reads.c`, `codec.c`, `engine.c`, `engine_tables.c`, `link.c`,
     `snapshot.c` and `store.c`. The `tests/unit/layout.c` cases that set
     them to 0 or `UINT32_MAX` go away. `tests/unit/client.c` grows the
     client's capacity to 64 members; use `VSR_MAX_MEMBERS`.
2. Add a new internal header `src/shapes.h` with fixed storage records. Each
   holds the public struct plus the inline arrays its pointers aim at:
   - `membership`: `struct vsr_membership` plus `members[VSR_MAX_MEMBERS]`;
   - `epoch`: `struct vsr_epoch` plus two membership records;
   - `blob`: `struct vsr_blob` plus `spans[VSR_MAX_SPANS]`;
   - `checkpoint`: `struct vsr_checkpoint` plus an epoch record plus manifest
     spans;
   - `entry`: `struct vsr_entry` plus a union of a blob record, a membership
     record and `struct vsr_check_epoch`;
   - `client`: `struct vsr_client_record` plus `spans[VSR_MAX_SPANS]`;
   - an operation root: a union of the fixed part of every operation's data
     graph. That covers SEND bodies (prepare, log state with epoch and
     checkpoint, recovery, fetch, state chunk, epoch, checkpoint, nonce),
     REPLY with membership and result spans, STORE with
     `VSR_MAX_STORE_CHANGES` changes, hard state, checkpoint and identity,
     APPLY, LOAD, READ_READY, and snapshot tasks with two checkpoints.

   Use `_Static_assert` on sizes and alignment.
3. In `src/owned.c`, copy each graph into its typed records and remove
   `vsr_operation_alloc`. A copy can no longer fail for lack of space once
   validation has bounded the counts. In `src/core.c` the per-operation
   stride becomes `sizeof(root) + batch_entries x (sizeof(entry) +
   sizeof(client))`, aligned; `metadata_size` goes away.
4. Core modules: the member arrays in `src/protocol.c` (current, previous,
   peers), `src/epochs.c` (pending memberships), `src/reads.c` and
   `src/checkpoint.c` become inline `[VSR_MAX_MEMBERS]` arrays or storage
   records, and their plan slices disappear. Offers in `src/transition.c`
   embed epoch and checkpoint records instead of `members * 4` and span
   slices.
5. I/O host: in `src/io/codec.c`, `*_graph_max` becomes `sizeof` of shape
   records. `*_wire_max` becomes constants in `src/io/wire.h`, derived from
   the caps and checked by `_Static_assert`. The five aggregates keep their
   runtime terms (`batch_entries`, `message_bytes`, `result_bytes`,
   `manifest_bytes`) but add fixed constants instead of formulas. In
   `src/io/store.c`, `epoch_bytes` and `state_bytes`, and in
   `src/io/snapshot.c`, `region_bytes`, become `sizeof` of shape records.
6. Docs:
   - `include/vsr.h`: the limits comment and the caps' comments.
   - `docs/vsr-api.md`, the "All limits are positive" paragraph: the
     configuration and span-count limits become compile-time caps, the same
     in every build of the header.
   - `docs/io-implementation.md`: the refused-REQUEST note that cites
     `limits.members` cites `VSR_MAX_MEMBERS`.
   - `README.md`: the arena paragraph no longer lists scatter/gather limits
     among caller choices.
   - `docs/changes.md`: a new entry in the existing format (change, reason,
     where, tests).

Checks:

- `spans_per_blob`, `limits.members` and `limits->members` appear nowhere in
  `src/`, `include/`, `tests/`, `examples/` or `docs/` outside this draft
  (grep).
- No multiplication by `sizeof(struct vsr_member)`, `sizeof(struct
  vsr_span)` or their wire twins remains outside `src/shapes.h` and the
  constants in `src/io/wire.h` (grep).
- `tests/unit/descriptors`:
  - Maximal graphs copy and compare equal: `VSR_MAX_MEMBERS` members in
    both memberships of every epoch, `VSR_MAX_SPANS` spans in every blob, a
    full batch of RECONFIGURE entries, and a STORE using every change type.
  - A graph one past either cap is rejected by validation.
- `tests/unit/codec`: existing vectors encode byte-identically. A maximal
  frame and a maximal load decode within their regions. A membership one
  past `VSR_MAX_MEMBERS` fails to decode.
- `tests/unit/client`: `vsr_client_begin` rejects a body one past either
  cap, and `vsr_client_layout` rejects `members` above `VSR_MAX_MEMBERS`.
- In an `--enable-fuzzing` build, `make fuzz` runs `frame`, `entry` and
  `recovery` with no crashes.
- `make check` passes under clang with ASan, UBSan and `--enable-werror`,
  and under gcc; `make lint` is clean.
- `make benchmark` reports arena bytes before and after, recorded in the
  change. Expect about 536 bytes per batch entry per operation slot (entry
  344 + client 192), against about 336 today at 5 members and 4 spans.

## Goal 2: counted payload units in the core (deferred)

Deferred by decision 1 and not part of this milestone. Kept as the plan for
when it is taken up. Recheck it against the code then: goals 1 and 3 change
files it names, and if goal 3 replaced the tail-ring byte term, step 7 no
longer applies.

Work:

1. Remove `pinned_payload_bytes` from `include/vsr.h`. The limits comment
   states the new bound: at most `input_leases` live leases, each within
   its kind's maximum. MESSAGE and LOG load: `message_bytes`. REQUEST:
   `command_bytes`. APPLY results: `batch_entries x result_bytes`. CAPTURE
   and FETCH: `manifest_bytes`. CLIENT load: `result_bytes`.
2. In `src/core.c`:
   - Remove `payload_bytes`, `reserved_bytes` and `progress_bytes` from
     `struct vsr`, `bytes` from `struct vsr_lease`, and `reserved_bytes` from
     `struct vsr_operation`.
   - `vsr_operation_acquire` takes no byte argument.
   - Admission keeps `reserved_leases`, the one- or two-lease reserve for
     control and other input, and relief on lease shortage.
   - The completion check `payload_bytes > reserved_bytes` becomes per-type
     maxima: LOAD against `read.max_bytes`; APPLY with count equal to the
     batch and each result within `result_bytes`; CAPTURE and FETCH
     manifests within `manifest_bytes`. Confirm each exists in
     `src/validate.c`; add any that is missing.
3. `plan_arena` drops the minimum budget. It keeps `input_leases >=
   transfers + 8` and `message_bytes >= command_bytes + manifest_bytes`.
4. In `src/protocol.c`:
   - Remove `vsr_protocol_available_bytes`; `vsr_protocol_emit` loses
     `completion_bytes`.
   - `vsr_protocol_load_log` requests `message_bytes`, and `apply_poll`
     batches up to `batch_entries`.
   - The cache relief at the end of the poll triggers on lease shortage
     only.
5. In `src/transition.c`:
   - `server_poll` sizes its load from the request less the manifest.
   - `fetch_budget` asks for `min(batch_entries, (message_bytes -
     manifest_bytes) / command_bytes)` entries.
   - `target_load` sizes by `message_bytes`.
6. `src/checkpoint.c` `maintenance_capacity` counts leases only.
7. The I/O host must change in the same goal, because the field disappears.
   In `vsr_io_store_check`, the tail-ring rule replaces
   `pinned_payload_bytes` with `input_leases x message_bytes`, which bounds
   the payload LOAD leases can pin. `tests/lib/io_world.c` sizes
   `cache_bytes` the same way; with its defaults the value is unchanged
   (16 x 4096 = 65536).
8. Docs:
   - `docs/vsr-api.md`: the limits paragraph and "Ownership and resource
     accounting".
   - `docs/design/model.md`: "Memory, scheduling, and failure" says payload quotas count
     logical bytes.
   - `README.md`: arena sentence.
   - `docs/implementation.md`: rows that cite the payload budget.
   - `docs/changes.md`: a new entry in the existing format (change, reason,
     where, tests).

Checks:

- `pinned_payload_bytes`, `available_bytes`, `progress_bytes` and
  `reserved_bytes` no longer appear in `src/` or `include/` (grep).
- `tests/regression/pressure_reload`, `lagging_reload` and
  `view_change_minimum` run at the minimum lease count (`input_leases =
  transfers + 8`). Their "insufficient" check becomes `input_leases - 1`,
  which must give `ELIMIT`. All three pass, and their rows in
  `tests/regression/README.md` say what they now exercise.
- Fault simulation: profile flag `2` becomes "exact minimum lease count with
  maximum-size commands", and `SCENARIO_MINIMAL` in
  `tests/fuzzy/scenario.c` drops the byte field. Run campaigns of at least
  1000 fresh seeds each on profiles 3, 6 and 7, plus every seed named in
  `tests/regression/README.md`, with no failures.
- `tests/unit/layout`, `unit/runtime`, `unit/validate` and
  `integration/api_contract` are updated. `make check` passes under clang and
  gcc, and `make lint` is clean.

## Goal 3: the I/O host's slab pool follows the counts

Work:

1. Write the failing test first, on `tests/lib/io_world`. Set up a backup
   whose `input_leases` exceeds the pool's receive share, with a log cache
   large enough to keep MESSAGE leases and peers that keep sending. Show
   that receiving stalls with no refused input to trigger relief. On
   `-ENOBUFS` the link only re-arms once a slab returns (`src/io/link.c`),
   and the core releases cached entries only on overwrite, truncation, its
   own lease shortage or refused input (`src/protocol.c`). If the stall does
   not reproduce, keep the test as a guard and record why.
2. Slab rule: the ring's share must be at least `links + streams + 4`
   plus, for every attached replica, `input_leases + events`. That sum is
   the replica's lease regions, each holding at most one slab.
   `vsr_io_attach` returns `ELIMIT` when the pool cannot cover the replicas
   attached so far plus the new one.
3. Ring-rule review:
   - `pin_floor` is the oldest pin's `begin`, and a pin spans from its first
     to its last record, unrelated records in between included.
   - So the rule bounds pinned payload, not pin span or age.
   - Establish with a test whether a STORE can stay held behind a
     long-lived hot pin.
   - If it can, replace the `pinned_payload_bytes` term in
     `vsr_io_store_check` with a bound on pin spans, or with a hot window:
     LOADs further than a window behind `head` are served cold into a slab.
     Prefer a hot window if pin spans cannot be bounded simply.
     `tests/lib/io_world.c` sizes `cache_bytes` by the new rule.
   - If it cannot, keep the term and record why.
4. Docs: the sizing rules in `include/vsr-io.h`, new decisions in
   `docs/io-design.md` (next free numbers, amending 36, 42 and 69, and
   recording the ring-rule outcome of step 3), and
   `docs/io-implementation.md` section 6.1 step 3.

Checks:

- The test from step 1 passes with the slab rule in place, and so does the
  ring test from step 3.
- `make check`, including `integration/uring_faults` and the `io_world`
  scenarios, passes under clang and gcc.
- `vsr_io_attach` returns `ELIMIT` for a pool one slab short of the rule
  (`tests/unit/engine`).

## Order

Build goal 1, then goal 3, each on its own branch. Goal 3 waits for goal 1:
both edit `src/io/store.c` and `tests/lib/io_world.c`, and goal 3's tests
should be written against limits without the removed fields. Goal 2 is
deferred.

## Memory cost and where it comes from

- Descriptor arena, goal 1. About 536 bytes per batch entry per operation
  slot, against about 336 today at 5 members and 4 spans.
- Slab pool, goal 3. A MESSAGE lease pins its whole slab whatever its
  size, so a byte budget cannot bound slabs held: a few small leases can
  pin as many slabs. A rule that guarantees receiving never stalls must
  count leases under either budget. This cost buys a guarantee that is
  missing today.
- Tail ring, goal 3. The term stays `pinned_payload_bytes` unless step 3
  replaces it; the decision records the cost of its replacement.
- Deferred goal 2 would make the tail-ring term `input_leases x
  message_bytes` (today `pinned_payload_bytes`, which can be as low as the
  minimum budget, about `message_bytes + 2 x command_bytes`). It would also
  couple concurrency to the memory bound through `input_leases`.

Slab-rule sizing examples for the target applications, with `events = 16`:

- Agent-coordination KV store: 64 KiB slabs and `input_leases = 256`. The
  slab rule adds about 272 slabs (17 MiB).
- SQLite page replication with transactions split at 1 MiB, 1 MiB slabs
  and `input_leases = 32`: the slab rule adds 48 slabs (48 MiB). At 4 MiB
  slabs it adds 192 MiB. SQLite has a single writer, so few requests are in
  flight and a small `input_leases` is natural.

## Considered and not chosen

The full TigerBeetle approach was considered and set aside:

- One fixed header plus one body buffer per message, the same format on the
  wire, in memory and on disk.
- Fixed log slots indexed by operation.
- Compile-time configuration.

It would remove the most code, but it rewrites `include/vsr.h`, the codec,
the store and the receive path. What it would save are per-byte passes on the
replication path:

- A checksum per peer on the primary (`link.c` via
  `vsr_io_codec_message_digest`).
- A copy into the tail ring and a record checksum on every replica.
- A checksum check on receive on backups.

Network round trips and flushes dominate the target applications, so those
savings matter little there. Its main cost is that one maximum size governs
every unit, which hurts most for SQLite page diffs:

- Typical commands are about 100 B to 10 KiB, while the maximum is set by
  large transactions.
- With 4 MiB units, 256 buffers reserve 1 GiB of RAM and 1024 log slots
  reserve 4 GiB of disk, nearly all empty.

## Open questions

None. Goal 3 step 3 settles the tail-ring term from its own test (decision
6). Goal 2 reopens its own questions when it is taken up.
