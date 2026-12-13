## shapes: Fixed descriptor shapes

Build "Goal 1: fixed descriptor shapes" of
`docs/design/draft/fixed-shapes-counted-units.md`: its work steps 1 to 6 and
every check listed under it. Read the draft's "Decisions" first; they are
settled and not to be reopened.

In short: add `VSR_MAX_MEMBERS 16u` and `VSR_MAX_SPANS 8u` to
`include/vsr.h` and remove `members` and `spans_per_blob` from
`struct vsr_limits`. Add `src/shapes.h` with fixed storage records and copy
operation graphs into them in `src/owned.c`, removing `vsr_operation_alloc`
and `metadata_size`. Make the member arrays in the core modules inline. Make
the I/O host's graph and wire maxima `sizeof` of the records and constants in
`src/io/wire.h`. Validation, the I/O decoders and the client check counts
against the caps.

This is greenfield: no backward-compatibility code of any form. Removed
fields go outright, with no aliases, deprecated fields, shims or version
bumps; update callers and tests instead of adapting them. Do not change the
wire or store formats. The existing codec vectors must still encode
byte-identically.

Do not touch the core's byte budget (`pinned_payload_bytes`, admission,
completion reservations, `plan_arena`'s minimum); that is goal 2, deferred.

Done when `make check` passes under clang with ASan, UBSan and
`--enable-werror` and under gcc, `make lint` is clean, `make fuzz` runs
`frame`, `entry` and `recovery` without crashes in an `--enable-fuzzing`
build, and the change records `make benchmark` arena bytes before and after.

## slabs: The I/O host's slab pool follows the lease counts
After: shapes

Build "Goal 3: the I/O host's slab pool follows the counts" of
`docs/design/draft/fixed-shapes-counted-units.md`: its work steps 1 to 4 and
every check listed under it. Read the draft's "Decisions" first; they are
settled and not to be reopened. Goal 2 is deferred, so the tail-ring term
under review is today's `pinned_payload_bytes`.

In short: first write the `tests/lib/io_world` test showing that receiving
stalls when a backup's `input_leases` exceeds the pool's receive share, and
keep it as a guard if it does not reproduce. Add the slab rule: the ring's
share covers `links + streams + 4` plus `input_leases + events` per attached
replica, and `vsr_io_attach` returns `ELIMIT` when the pool cannot cover the
replicas attached so far plus the new one. Then test whether a STORE can
stay held behind a long-lived hot pin. If it can, replace the
`pinned_payload_bytes` term of the tail-ring rule in `vsr_io_store_check`,
preferring a hot window if pin spans cannot be bounded simply. If it cannot,
keep the term and record why. Record the outcome as new decisions in
`docs/io-design.md`, amending 36, 42 and 69, and update `include/vsr-io.h`
and `docs/io-implementation.md` section 6.1.

This is greenfield: no backward-compatibility code of any form.

Done when the stall test and the ring test pass with the rules in place,
`tests/unit/engine` shows `vsr_io_attach` returning `ELIMIT` for a pool one
slab short, and `make check` (including `integration/uring_faults` and the
`io_world` scenarios) passes under clang and gcc.
