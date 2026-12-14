# A RESTORE deletes client entries whose admission is still in flight

Kind: bug
Affects: `src/io/store.c`

decisions/admission-in-flight-flag counts a client admitted by
`vsr_io_store_admit` toward `max_clients` from its REQUEST event until
the store indexes its request or a non-OK REPLY ends the admission: the
entry has `inflight` set and no record. Most sweeps keep such an entry:
`client_prune` and `keep_nonempty` (TRIM, TRUNCATE, `retained_rebuild`)
keep any entry in flight. A RESTORE doesn't:

- With its base file loaded, `apply_restore` calls `base_apply` with
  `BASE_FROM_RESTORE`, which sweeps with `keep_in_base`. That keeps only
  entries the file covers (`next_offset` set), and a freshly admitted
  entry has none.
- With no file loaded (a witness, or recovery replaying), it sweeps with
  `keep_none`.

The admitted request is still live: it may sit in the replica's event
queue, or in a route the core holds. `clients_count` now omits it, so
admission can let in more than `max_clients` clients. When the request
is later appended, `client_get` in `apply_append` (or in a CLIENTS
record's apply) can find the table full and return `FAILED`, which
fences the replica: the failure decisions/max-clients-admission says
admission prevents. A non-OK REPLY for the request then finds no entry,
which is harmless.

No test drives an admission across a RESTORE.

To close it: keep entries with `inflight` set across both sweeps (an
in-flight entry the file doesn't cover keeps no record and no base
offset), and add a unit case that admits a client, applies a RESTORE,
and checks that admission still counts it.
