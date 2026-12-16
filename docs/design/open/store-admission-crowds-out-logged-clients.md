# Admitted requests can take the places the log's clients need

Kind: bug
Affects: `src/io/store.c`, `src/io/loop.c`

Found by reading the code; no test keeps it.

A client admitted by `vsr_io_store_admit` takes an entry of the client
table, up to `max_clients` (decisions/admission-in-flight-flag). So does
every client the log brings, and `client_get` finds no place for a new one
once the table is full, whatever its entries hold. The STORE is then
`FAILED`, which fences the replica.

The primary's admission keeps the group within `max_clients`, but any
replica admits: `vsr_io_submit` doesn't ask whether it is the primary.
With a backup's table one entry short of full:

1. The backup admits a REQUEST from a client it doesn't know. The entry
   takes the last place. The core answers NOT_PRIMARY, and only that REPLY,
   once routed, frees it (`vsr_io_store_replied`).
2. The primary has admitted another new client, the group's last, and the
   backup packs an APPEND naming it. `apply_append` finds no place.

The window lasts from the submit to the REPLY's routing. One update can
close it too late: `vsr_io_engine_route` routes an update's STOREs before
its REPLYs.

Two other paths meet the same limit:

- a base file's records: `vsr_io_store_base_record` returns `ELIMIT`, and
  the snapshot module fails the load, which fences;
- a replay during recovery: `vsr_io_submit` admits while the store is
  still recovering, so `index_apply` or `retained_rebuild` can find the
  table full, and the recovery fails.

decisions/max-clients-admission and the comment on `vsr_io_submit` in
`include/vsr-io.h` say that admission keeps every replica within the
limit. That holds for what the group completes, not for a backup's own
admissions.

To close it: let what the log brings take a place whatever is in flight,
and decide what becomes of an admitted request that no longer has one.
