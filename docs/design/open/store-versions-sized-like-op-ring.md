# The versions table is sized like the op ring

Kind: gap
Affects: `src/io/store.c`, `include/vsr-io.h`

The versions table holds the entries a TRUNCATE replaced. It has
`max_entries` rows, the same as the op ring (`vsr_io_store_size`). Rows
stay until a RECLAIM passes the transaction that truncated them
(`versions_reclaim`), so the table holds every suffix truncated since
then. Only the core's uncommitted suffix can be truncated, and it is far
shorter than the retained log, so one TRUNCATE uses few rows. Nothing
bounds how many TRUNCATEs come between two RECLAIMs, though, and a
TRUNCATE that finds the table full fails its transaction `FAILED`
(`apply_truncate`), which fences the replica.

To close it: state from the core a bound on the uncommitted suffix and on
the rows held between RECLAIMs, then size the versions table by it.
