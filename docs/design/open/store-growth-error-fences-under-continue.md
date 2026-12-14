# A failed growth FALLOCATE fences the store under CONTINUE

Kind: bug
Affects: `src/io/store.c`

Under `VSR_IO_WRITE_ERROR_CONTINUE` a write, superblock or flush error
makes the store memory-only: it stops touching the disk and serves from
memory, taking new slots from the table (decisions/no-split-writes).
`vsr_io_write_error` in `include/vsr-io.h` describes CONTINUE as "keep
serving from memory".

A growth FALLOCATE is the one disk operation of a running store that
`file_done` (`FILE_GROW`) does not send to `write_error`: a negative
result calls `store_fail` under either policy. The likeliest error,
`ENOSPC` on a full disk, so fences a replicated backup that a failed
record write on the same disk would have left serving. A growth already
in flight when a write error enters memory-only mode fences the same way
if it fails.

How it shows: a log under CONTINUE that grows towards `max_segments` on
a disk that fills. No test drives it; `tests/integration/uring_faults.c`
fails record writes only.

To close it: route a failed growth through `write_error`, so CONTINUE
goes memory-only and takes the slot from the table, and add a unit case
with a failing growth under each policy. If fencing is the intent
instead, record that in decisions/no-split-writes.
