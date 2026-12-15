# A CLIENT load reading a stored but unsafe RESTORE can fence the replica

Kind: bug
Affects: `src/protocol.c`

`route_load_complete` treats a completed client record whose op is above
`vsr_status.committed` as inconsistent storage and fences the replica with
`VSR_FAILURE_STORAGE`. `vsr_status.committed` is `stable_commit`, the
commitment of the latest *safe* HARD_STATE. A CLIENT load, though, names
`stored_sequence`, and reads the *stored* revision.

A checkpoint restoration stores RESTORE_CHECKPOINT with a HARD_STATE whose
commitment is at least the checkpoint's op. The restored client base holds
records up to that op. Under `VSR_DURABLE` the transaction is stored, and so
readable, before its SYNC makes it safe. Only once it is safe do
`stable_commit` rise and the checkpoint module call
`vsr_protocol_history_changed`. A route that issues a CLIENT load in that
window reads the restored base. If that load completes before the SYNC, it
passes the history-generation check and can return a record above the
replica's old `stable_commit`. That fences a replica whose store is
consistent.

Routes keep loading outside NORMAL. A route reaches CLIENT from WAIT, from
a RETRY or from a decision's reload, so one can be loading during a state
transfer. Under `VSR_REPLICATED` the transaction is safe as soon as it is
stored, and there is no window. No test reproduces this. It is read from
the code.

It is closed when the bound follows the revision the load reads (for
instance the commitment of the stored prefix, as `readable_begin` follows
the stored retained begin), or when a route issues no CLIENT load while a
RESTORE is stored but not safe. A test should drive a route's CLIENT load
through that window.
