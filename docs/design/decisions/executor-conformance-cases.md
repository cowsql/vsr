# The conformance suite fixes the cases where the kernel decides

Governs: `src/io/uring.c`, `src/io/uring.h`, `tests/lib/uring_executor.c`, `src/sim/exec.c`, `src/sim/net.c`, `src/sim/disk.c`, `tests/integration/executor_conformance.c`, `tests/unit/sim_world.c`, `tests/unit/uring_translate.c`
Formerly: 65

The contract settles these cases on both executors:

- `BUFFER_SELECT` receives are issued poll-first on the ring, so `-ENOBUFS`
  happens at a delivery, never at arming.
- `update_buffer` of a region a pending record uses is a caller error. The
  simulation reports it as `-EBUSY`; the ring returns 0 and the kernel keeps
  the old registration alive until those records complete.
- `GETSOCKOPT` serves level `SOL_SOCKET` only, and other levels complete
  `-EOPNOTSUPP`; `SETSOCKOPT` serves every level.
- `ACCEPT` with `DIRECT` and no free slot accepts and closes that
  connection: `-ENFILE` ends the multishot and the peer sees a reset, while
  later connections stay queued.
- `O_DIRECT` requires `offset` and `length` aligned to the logical block,
  else `-EINVAL`, and the address only to the device's DMA alignment, which
  the simulation does not check.
- `CANCEL` without `ALL` cancels one matching record; which one is
  unspecified. `-EALREADY` from `CANCEL` is timing-dependent on the ring.
- `user_data` `UINT64_MAX` is reserved: `submit_and_wait` returns `-EINVAL`
  for a record carrying it.
- A second `register_files` or `register_buffers` is `-EBUSY`; `buffer_ring`
  for a registered group is `-EEXIST`; unregistering or providing to an
  unknown group is `-ENOENT`; an index outside a table is `-EINVAL`.

Why: in each case the kernel's behaviour was fixed by the hardware or the
kernel and the simulation had to follow, or the contract left a value
unspecified that the two executors then chose differently.

Rejected:

- Counting pending region users in the ring executor, to refuse
  `update_buffer` there too: bookkeeping on every record for a caller error.
- Queuing an unslotted direct accept: the kernel does not, and the
  simulation follows the kernel.
