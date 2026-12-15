# The ring's memory is the kernel's, mapped from the ring descriptor

Governs: `src/io/uring.c`, `src/io/uring.h`
Formerly: 66

- The ring's shared memory (the submission and completion rings and the SQE
  array) is the kernel's: mapped from the ring descriptor, and unmapped
  before the descriptor is closed. The caller's executor region holds only
  executor state and tables.
- `vsr_io_uring_deinit` first drains the ring with
  `IORING_REGISTER_SYNC_CANCEL` and discards the completions.
- Without `SQPOLL`, the ring is set up with `DEFER_TASKRUN` and
  `TASKRUN_FLAG`, so reap enters to run deferred task work only when
  `IORING_SQ_TASKRUN` (or `IORING_SQ_CQ_OVERFLOW`) says it waits. Under
  `SQPOLL` the SQ thread runs it.
- Besides the opcode probe (decisions/io-uring-baseline), init requires the
  feature bits `SINGLE_MMAP`, `NODROP`, `EXT_ARG`, `REG_REG_RING`,
  `MIN_TIMEOUT`, `RSRC_TAGS`, `CQE_SKIP` and `LINKED_FILE`.

Why: the kernel finishes a closed ring asynchronously and still writes the
ring words afterwards, so ring memory inside the caller's region was written
after deinit had returned it: a nondeterministic crash under gcc, hidden by
ASan's quarantine under clang. The drain bounds what can still complete
during teardown.

Rejected:

- `NO_MMAP` over caller memory: the kernel writes it after deinit returns.
- Leaving the caller's region pinned until the kernel is done with it: that
  time is unknowable.
