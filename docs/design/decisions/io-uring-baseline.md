# The executor drives io_uring by raw syscalls on Linux 6.18 or later, with no fallback

Governs: `src/io/uring.c`, `src/io/uring.h`, `src/io/uapi/io_uring.h`, `tests/integration/uring_refusals.c`, `tests/integration/executor_conformance.c`
Formerly: 5, 52, 53, 104

The executor drives io_uring through the raw `io_uring_setup`,
`io_uring_enter` and `io_uring_register` syscalls over a vendored copy of the
kernel's UAPI header: `src/io/uapi/io_uring.h` with `io_uring/zcrx.h`,
GPL-2.0 WITH Linux-syscall-note, Linux 7.2.6's `headers_install` output with
one include redirected to the copy beside it. No io_uring library and no
system io_uring header is used, so every opcode and flag the executor uses is
declared whatever the machine's `linux-libc-dev`, and `libvsr.a` depends on
libc alone (decisions/one-library-archive). The record-to-SQE translation
table and its unit test (`tests/unit/uring_translate.c`) are the executor's.

The kernel baseline is Linux 6.18, tested on 6.18 and 7.2. Init checks the
kernel once and never again:

- It probes the opcode table once (`IORING_REGISTER_PROBE`) and reads the
  feature bits the ring reports, and refuses a kernel lacking an opcode or a
  required feature bit with `-ENOSYS`. The required bits are listed in
  decisions/ring-memory-is-the-kernels.
- When `io_uring_setup` itself fails with `-EINVAL`, init tells an old
  kernel from bad options: it creates a plain one-entry ring and returns
  `-ENOSYS` when that ring lacks a required feature bit, else `-EINVAL`. The
  extra ring exists only on that failure path.
- `tests/integration/uring_refusals` tests the refusals on a current kernel
  by emulating older ones under a seccomp filter: `SECCOMP_RET_ERRNO` for a
  kernel without io_uring, and `SECCOMP_RET_USER_NOTIF` answered by a
  supervisor thread for the setup flags, feature bits and opcode table of
  Linux 6.1, 6.11, 6.14 and a kernel without networking.

A vectored zero-copy send from a registered region is issued as `SENDMSG_ZC`
with `FIXED_BUF` and an iovec, supported since 6.15, on every kernel, because
`SEND_ZC` accepts the vectorized fixed-buffer combination only from 7.x. The
substitution is one opcode in the translation table, with identical
completions.

There is no runtime fallback of any kind: a kernel that passes init is
meant to have every feature the design uses, and one that does not is
refused. Init's checks stop short of the baseline
(open/uring-baseline-unchecked-features).

Why: each part has its own reason.

- The library used only the ring plumbing (setup, memory layout, enter,
  register), whose protocol is UAPI. liburing 2.15 or later ships in no
  distribution, so every consumer had to build it from source, and the
  system UAPI header was what actually limited the build. liburing's inline
  helpers hid NULL SQEs and the enter flags of each call, and tripped
  compiler diagnostics across versions. The simulation already mirrors the
  raw semantics.
- Probing and fallbacks are complexity with no user; one check at init
  keeps every later path single.
- A version-gated dual send path would be exactly the fallback the design
  excludes, while `SENDMSG_ZC` costs one table entry.
- Every kernel before 6.6 refuses `NO_SQARRAY` with `-EINVAL`, not
  `-ENOSYS`, so on Debian 12's 6.1 init failed with `-EINVAL` and the ring
  tests failed instead of skipping. Every setup flag the executor uses
  predates `IORING_FEAT_MIN_TIMEOUT` (6.12), so the plain ring's features
  decide exactly.

Rejected:

- A 6.1 LTS baseline with probed extras: probing and fallbacks are
  complexity with no user.
- Keeping liburing, optionally or as a build-time backend: it ships nowhere
  at the needed version and adds nothing over the UAPI protocol.
- Dropping `FIXED_BUFFER` on vectored zero-copy sends: loses registered-buffer
  zero copy.
- A probe-selected dual path between `SEND_ZC` and `SENDMSG_ZC`: a fallback
  by another name.
- Mapping every `-EINVAL` from setup to `-ENOSYS`: misreports bad options,
  such as an SQPOLL CPU that does not exist.
- A kernel version check through `uname`: versions say nothing reliable
  about the features a kernel reports.
- A test-only hook in the library to emulate old kernels: the seccomp filter
  tests the real code path.
