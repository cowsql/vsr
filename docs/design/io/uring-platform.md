# io_uring platform and headers

Covers: no files (companion to [uring.md](uring.md))
Contract: `include/vsr-io.h`
Tests: `tests/integration/uring_smoke.c`, `tests/integration/uring_refusals.c`

## Platform baseline

The kit needs Linux 6.18 or later (decisions/io-uring-baseline). The caller
owns ring setup and must meet the requirements in `include/vsr-io.h`.
Kit initialization does not probe the kernel, and an unsupported operation
or registration fails when first used. The required setup includes
`SUBMIT_ALL` and ordinary SQE and CQE sizes, without `IOPOLL`.

The translation uses multishot receive, incremental provided-buffer rings,
zero-copy and vectored sends, vectored fixed-buffer reads and writes,
linked direct descriptors, peek receives, injected NOP results and the
socket command for socket options. It uses `IORING_REGISTER_PBUF_STATUS`
when provisioning with too little cached room. `SEND_ZC` accepts
`IORING_SEND_VECTORIZED` together with `IORING_RECVSEND_FIXED_BUF` only
from Linux 7.x, so a vectored zero-copy send from a registered region uses
`SENDMSG_ZC` with `FIXED_BUF` and an `msghdr`, supported since 6.15. There
is no version-dependent path. Zero-copy receive is not used
(open/uring-zero-copy-receive), nor are splice and pipes (decisions/no-splice).

The Linux test driver uses `SINGLE_MMAP`, `NODROP`, extended waits
(`EXT_ARG`, `MIN_TIMEOUT`), registered ring indexes, synchronous cancel and,
when requested, NAPI dynamic tracking or SQPOLL. Registered wait regions
are not used: a wait's argument is on the stack. The test driver's choices
of flags, queue sizes and registration order are not additional ring
requirements for applications.

## The vendored headers

`src/io/uapi/io_uring.h` and `src/io/uapi/io_uring/zcrx.h` are the
kernel's UAPI headers of Linux 7.2.6, as `make headers_install` installs
them. [`src/io/uapi/README.md`](../../../src/io/uapi/README.md) gives their
origin, checksums, licence, local changes and refresh procedure. The kit
and test driver get the declarations they use regardless of the build
machine's `linux-libc-dev`. `io_uring.h` includes `"io_uring/zcrx.h"`, the
copy beside it; neither uses the system io_uring header. `src/io/uring.h`
defines `__DECLARE_FLEX_ARRAY` when the system's `<linux/stddef.h>` predates
it (Linux 5.16), and includes the UAPI with `-Wpedantic` silenced for the
empty struct and enumerator above `INT_MAX`.

A refreshed header must keep the layouts asserted in `src/io/uring.c` and
`tests/lib/uring_executor.c`. `zcrx.h` is there because `io_uring.h` includes
it; neither uses anything from it.
