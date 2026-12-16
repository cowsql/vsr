# The store never splits or resubmits a write; a short write is a write error

Governs: `src/io/store.c`, `src/io/store.h`, `tests/unit/store.c`, `tests/integration/uring_faults.c`
Formerly: 70, 125

Executor lengths are 32-bit and the kernel caps one write, so the store
never splits or resubmits one. `vsr_io_store_check` requires:

- `segment_bytes + 2 * block_bytes <= UINT32_MAX`: creation preallocates
  one slot per FALLOCATE;
- `write_behind_bytes + max_record_bytes + block_bytes <= 1 GiB`: the
  largest single write, since the write-behind hold bounds the unissued
  bytes.

A write or superblock completion that is short or negative is a write
error, and so is a failed flush. It is handled by `on_write_error`:

- FENCE: the store fences.
- CONTINUE, meant for replicated mode: the store goes memory-only. It
  stops writing, flushing, growing and rewriting the superblock, and
  slots grow in the table without FALLOCATE. Every SYNC still queued, and
  every later one the sequence already on media (`flushed`, or `written`
  in DSYNC mode) doesn't satisfy, completes `FAILED`. The store doesn't
  check the durability mode: under `VSR_DURABLE` the next SYNC fails,
  which fences the replica.

A shortage or a lack of room while the store opens is none of these: the
open waits and tries again (decisions/an-open-waits-for-resources).

A failed FALLOCATE is not a write error: whether it preallocates at
creation or grows the file by a slot, it fences the store under CONTINUE
as under FENCE (for growth that is a bug:
open/store-growth-failure-fences). A write, flush or superblock error while the log is being
created fences the store under CONTINUE as under FENCE. The RECOVERY
load, or the STOREs a RECOVER warm-up held, complete `FAILED`.

Why:

- A short write of a preallocated file is an error in practice.
  Resubmitting the remainder would put two writes over one block range.
- A log that could not be created has nothing to serve from memory. The
  store would stay CREATING for ever, its RECOVERY load never completing.
- In memory-only mode no flush is issued again, so a SYNC could only hang,
  and `vsr.h` requires exactly one completion per op. A non-OK SYNC
  fences, which is what a durable replica that can't write deserves. A
  replicated one never SYNCs.

Rejected:

- Splitting writes at 1 GiB: the check makes every write fit.
- Resubmitting a short write's remainder: two writes over one block range.
- Going READY memory-only after a failed creation: there is nothing in
  memory to serve.
- Leaving SYNCs pending: they would never complete.
