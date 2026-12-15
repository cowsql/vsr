# A DROP of the client base closes its slot without waiting for a cold read

Kind: bug
Affects: `src/io/snapshot.c`

decisions/snapshot-base-slot holds that a slot closed under an in-flight
cold read could be reused before the read completes. `base_track`
therefore starts no RELEASE while `store.cold_active` is set, and leaves
`store.base_slot` alone while a cold read is in flight.

The DROP job doesn't check this. (A discard never closes the base: it
only removes a failed capture, or a fetched file no load adopted.) When the core drops the id
that is still `store.client_base_id`, the poll starts the DROP job once
the entry has no reader and no job. `prepare_entry` then issues the
CLOSE of the entry's kept slot, which is the base slot, whether or not
the store has a CLIENT load reading through it. `unlink_job_done` sets
`store.base_slot` to -1 at that CLOSE's completion, also with a cold read
in flight. A store read and the CLOSE in one submission are not ordered,
so the read may find the slot already empty or holding another file.

The core normally drops only checkpoints it has moved past, so the base
is rarely dropped. The module still allows it, and `tests/unit/snapshot.c`
drops the base with no cold read out.

To close it: have the DROP job wait to issue the
base's CLOSE until `store.cold_active` is clear, as RELEASE does. Add a
test that holds a store cold read of the base while the base is dropped.
