# The store never splits a write; a short one failed, and goes out again whole

Governs: `src/io/store.c`, `src/io/store.h`, `tests/unit/store.c`, `tests/integration/uring_faults.c`
Formerly: 70, 125

Executor lengths are 32-bit and the kernel caps one write, so the store
never splits a write, nor resubmits a part of one. `vsr_io_store_check`
requires:

- `segment_bytes + 2 * block_bytes <= UINT32_MAX`: creation preallocates
  one slot per FALLOCATE;
- `write_behind_bytes + max_record_bytes + block_bytes <= 1 GiB`: the
  largest single write, since the write-behind hold bounds the unissued
  bytes.

Only the bytes written again after a failed flush can be more than that
bound: up to the whole ring. They are planned as several writes, each within
the bound (decisions/failed-flush-writes-again).

A write or superblock completion that is short or negative is a failed
write. Once the store is READY the whole write goes out again
(decisions/store-waits-for-disk). While the store opens, a shortage or a lack
of room makes the open wait and try again
(decisions/an-open-waits-for-resources). Any other failed write, flush or
FALLOCATE of an open fences the store: the RECOVERY load, or the STOREs a
RECOVER warm-up held, complete `FAILED`.

Why:

- A short write of a preallocated file is an error in practice.
  Resubmitting the remainder would put two writes over one block range.
- A log that failed to be created is not there to wait for. Without the
  fence the store would stay CREATING for ever, its RECOVERY load never
  completing.

Rejected:

- Splitting writes at 1 GiB: the check makes every write fit.
- Resubmitting a short write's remainder: two writes over one block range.
