# The versions table is sized like the op ring

Kind: gap
Affects: `src/io/store.c`, `include/vsr-io.h`

The versions table holds the entries a TRUNCATE replaced. It has
`max_entries` rows, the same as the op ring (`vsr_io_store_size`). This is
conservative: only the core's uncommitted suffix can be truncated, and it
is far shorter than the retained log.

To close it: state from the core a bound on the uncommitted suffix, then
size the versions table by it.
