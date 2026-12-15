# A failed growth FALLOCATE fences the store under CONTINUE

Kind: bug
Affects: `src/io/store.c`

When a STORE needs a slot and none is free, the store grows the file by
one slot: a FALLOCATE, then the superblock naming the slot. In
`file_done`, a negative result for `FILE_GROW` calls `store_fail`, which
fences the store whatever `on_write_error` says.

Under `VSR_IO_WRITE_ERROR_CONTINUE` a failed write, flush or superblock
write puts the store in memory-only mode instead, and in that mode new
slots come from the table without a FALLOCATE
(decisions/no-split-writes). `vsr_io_write_error` in `include/vsr-io.h`
describes CONTINUE as "keep serving from memory". A full disk (`ENOSPC`)
is the likeliest error on the write path, and the log is preallocated, so
growth is where it shows: a replicated replica that a failed record write
on the same disk would have left serving fences there instead. The same
holds for a growth FALLOCATE already in flight when a write error puts
the store in memory-only mode: if it then fails, the store fences.

It takes a log under CONTINUE that grows towards `max_segments` on a disk
that fills. No test drives a failed growth FALLOCATE under CONTINUE;
`tests/integration/uring_faults.c` fails record writes only.

decisions/no-split-writes states that a failed FALLOCATE fences under
CONTINUE as under FENCE. For growth that is this bug, not a settled
choice.

To close it: decide whether CONTINUE covers growth. If it does, treat a
failed `FILE_GROW` under CONTINUE as `write_error`: set `growth` back to
`GROWTH_NONE`, so that the held STORE takes a table slot. Add a unit case
with a failed growth FALLOCATE under each policy, and amend the decision.
If fencing is the intent instead, say why in the decision.
