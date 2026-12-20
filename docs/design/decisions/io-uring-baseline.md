# The Linux ring kit uses the vendored UAPI on Linux 6.18 or later, without probing

Governs: `src/io/uring.c`, `src/io/uring.h`, `src/io/uapi/io_uring.h`, `tests/lib/uring_executor.c`, `tests/integration/uring_refusals.c`, `tests/integration/executor_conformance.c`
Formerly: 5, 52, 53, 66, 104

The kit translates records and registers buffers on a borrowed ring. It
uses `io_uring_register` through `syscall(2)` and a vendored copy of the
kernel's UAPI: `src/io/uapi/io_uring.h` and `io_uring/zcrx.h`, GPL-2.0 WITH
Linux-syscall-note, Linux 7.2.6's `headers_install` output with one include
redirected to the copy beside it. No io_uring library or system io_uring
header is needed. The test driver also uses raw `io_uring_setup` and
`io_uring_enter`; applications choose their own ring plumbing.

The supported baseline for the kit is Linux 6.18. Neither kit init nor
the test driver probes opcodes or uses a fallback for older kernels.
Requirements for an application-owned ring are in `include/vsr-io.h`:
`SUBMIT_ALL`, ordinary SQE and CQE sizes, no `IOPOLL`, and the caller's sparse
file and buffer tables covering the engine's reservations. One thread
prepares, submits, reaps and registers. An older kernel reports missing
operations when called, not through a version check at init. The only
system calls in prep serve `GETDENTS` and a `PROVIDE` head refresh on
insufficient cached room (decisions/directory-listing and
decisions/provided-ring-head). The test driver maps the kernel's own ring
pages and uses its caller's storage only for state and translation tables.
Closing a ring is asynchronous: it cannot establish that request targets
or translations can be reclaimed (decisions/executor-is-the-seam).

A vectored zero-copy send from a registered region uses `SENDMSG_ZC` with
`FIXED_BUF`, not `SEND_ZC` with a vectored fixed buffer. The former works
from 6.15, the latter from Linux 7.x. Both have the same completions.

Why: the kit needs kernel declarations and a register syscall, not a
ring library. The vendored header keeps the build independent of the
system header package. Choosing the older of two equivalent opcodes
keeps one translation path. Avoiding kernel probes keeps application
startup independent of the translator.

Rejected:

- A library-owned ring or a probe and fallback selected by kernel version:
  the application already sets up the ring and may use it for other work.
- A liburing build dependency: the kit uses the UAPI directly.
- `NO_MMAP` in the test driver: the kernel may still write ring words after
  close, into memory the caller could otherwise reuse.
- Dropping registered memory from vectored zero-copy sends: loses the
  fixed-buffer send path.
