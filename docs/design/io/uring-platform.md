# io_uring platform and headers

Covers: no files (companion to [uring.md](uring.md))
Contract: `include/vsr-io.h`
Tests: `tests/integration/uring_smoke.c`, `tests/integration/uring_refusals.c`

This page describes the owning executor's kernel requirements and the headers
used to implement both the executor and the borrowed-ring kit.

## Platform baseline

The baseline is Linux 6.18 (decisions/io-uring-baseline). Init checks the
kernel once ([executor invariant 2](uring.md#invariants)). The required
feature bits are `SINGLE_MMAP` (one mapping holds both rings), `NODROP`
(a full CQ overflows into a list
instead of dropping), `EXT_ARG` and `MIN_TIMEOUT` (the wait argument with a
timeout and a minimum wait), `REG_REG_RING` (register calls through the
registered ring), `RSRC_TAGS` (the tagged table updates), `CQE_SKIP`
(`SKIP_SUCCESS`) and `LINKED_FILE` (a `DIRECT` slot opened earlier in a
chain). The required opcodes are every one the translation emits, the wake
poll's `POLL_ADD` included.

When `io_uring_setup` itself fails with `-EINVAL`, the cause is either bad
options or a kernel that does not know a setup flag. Every kernel before
6.6 refuses `NO_SQARRAY` that way. `classify_refusal` then creates a plain
one-entry ring and returns `-ENOSYS` when its feature bits lack a required
one, else `-EINVAL`. `-ENOSYS` and `-EPERM` from setup (no io_uring, or
io_uring disabled for the caller) pass through unchanged.

The design relies directly on these kernel features: multishot receive,
provided-buffer rings with incremental consumption, zero-copy send
from registered buffers, vectored fixed-buffer disk reads and writes, the
extended wait argument with a minimum wait, bind and listen as ring
operations, direct descriptors and peek receives. It also uses vectored
sends (`IORING_SEND_VECTORIZED`), injected NOP results
(`IORING_NOP_INJECT_RESULT`), the socket command for socket options, the
buffer-ring status query (`IORING_REGISTER_PBUF_STATUS`), synchronous
cancel (`IORING_REGISTER_SYNC_CANCEL`) and NAPI registration with a
tracking mode. Init checks opcodes and feature bits only, not the SQE
flags and register calls among these
(open/uring-baseline-unchecked-features). Registered wait regions are not
used: the wait argument is a stack structure per call. Zero-copy
receive is not used (open/uring-zero-copy-receive), nor are splice and
pipes (decisions/no-splice).

`SEND_ZC` accepts `IORING_SEND_VECTORIZED` together with
`IORING_RECVSEND_FIXED_BUF` only from Linux 7.x. A vectored zero-copy send
from a registered region is therefore `SENDMSG_ZC` with `FIXED_BUF` and a
`struct msghdr` naming the vectors, supported since 6.15, on every kernel
(decisions/io-uring-baseline).

## The vendored headers

`src/io/uapi/io_uring.h` and `src/io/uapi/io_uring/zcrx.h` are the
kernel's UAPI headers of Linux 7.2.6, as `make headers_install` installs
them. [`src/io/uapi/README.md`](../../../src/io/uapi/README.md) gives their
origin, checksums, licence, local changes and refresh procedure. The
copies declare every opcode, flag and structure the executor uses,
whatever the build machine's `linux-libc-dev`. The one local change that
matters: `io_uring.h` includes `"io_uring/zcrx.h"`, the copy beside it,
so no system io_uring header is read. `src/io/uring.h` defines
`__DECLARE_FLEX_ARRAY` when the system's `<linux/stddef.h>` predates it
(Linux 5.16), and includes the header with `-Wpedantic` silenced, because
the header uses an empty struct and an enumerator above `INT_MAX`.

A refreshed header must keep every layout `uring.c` asserts
([executor invariant 1](uring.md#invariants)).
`zcrx.h` is there because `io_uring.h` includes it; the executor uses
nothing from it.
