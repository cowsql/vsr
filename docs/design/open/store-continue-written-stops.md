# After a write error under CONTINUE, `written` stops advancing

Kind: gap
Affects: `src/io/store.c`

Under `VSR_IO_WRITE_ERROR_CONTINUE`, the first failed write sets
`store->error`. From then on, `write_done` advances `written` for no
write, not even an earlier write that completes OK after the failure. The
store then serves from memory and fails every SYNC, so nothing depends on
those writes for durability. But `written`, and the `written` that
`vsr_io_store_status` reports, understate what is on disk.

To close it: advance `written` over the completed prefix that precedes
the failed write, and stop it at that write.
