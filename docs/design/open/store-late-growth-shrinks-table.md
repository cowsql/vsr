# A growth that completes in memory-only mode can shrink the slot table

Kind: bug
Affects: `src/io/store.c`

Under `VSR_IO_WRITE_ERROR_CONTINUE` a write error can arrive while a
growth's FALLOCATE is in flight: a record write, a flush or an idle
superblock write may be out at the same time. The store goes memory-only,
and each STORE that finds no slot adds one to the table (`slots++` in
`store_pack`), without a FALLOCATE.

When the growth then completes, the `FILE_GROW` case of `file_done` sets
`slots` to the file's slot count. If the table took two or more slots
meanwhile, `slots` falls back below slots that are in use, the current
one included. `segment_free_slot`, the freeing and
`vsr_io_store_status` no longer see them. The next STORE that needs a
slot takes one of them again with `slots++`: `segment_open` traps in a
debug build, and with `NDEBUG` it overwrites the entry of a live segment.

It takes a FALLOCATE slow enough for the STOREs to fill a whole segment
before it completes. No test drives it.

To close it: in memory-only mode, let a completed growth only raise
`slots`, never lower it. Add a unit case that holds a growth's FALLOCATE
across a write error and the STOREs that fill two segments.
