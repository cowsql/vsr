# A SYNC's flush waits for the latest SYNC's sequence

Kind: gap
Affects: `src/io/store.c`

In FDATASYNC mode, `vsr_io_store_sync` raises `flush_target` to the
largest pending SYNC sequence. `prepare_flush` issues a SYNC's flush only
once `written` reaches `flush_target`. An earlier SYNC whose records are
already written therefore waits for a later SYNC's records. If a later
STORE is held (by the write-behind allowance, a ring pin or a missing
slot), the earlier SYNC waits for the hold to end. The store's own flushes
(`flush_request`) no longer wait for `flush_target`, so this delays SYNCs
but does not block them.

To close it: issue a flush once `written` covers the lowest pending SYNC,
and complete each SYNC its flush covers.
