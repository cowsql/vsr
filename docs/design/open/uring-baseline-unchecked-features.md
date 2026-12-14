# Init admits kernels older than the baseline when they pass its checks

Kind: bug
Affects: `src/io/uring.c`

decisions/io-uring-baseline sets the baseline at Linux 6.18 and says that a
kernel that passes init has every feature the design uses. Init checks
feature bits (`REQUIRED_FEATURES`, the newest being `MIN_TIMEOUT`) and the
opcode table (`required_opcodes`, the newest being `READV_FIXED` and
`WRITEV_FIXED`). Those checks stop at what Linux 6.15 has.

The executor also uses features that no check covers: the SQE flag
`IORING_SEND_VECTORIZED` on `SEND` and `SEND_ZC` (every `VECTORED` send,
which `src/io/link.c` builds), `IORING_NOP_INJECT_RESULT` on the failure
NOP, `IOU_PBUF_RING_INC`, the `IORING_REGISTER_PBUF_STATUS` and
`IORING_REGISTER_SYNC_CANCEL` register calls, and NAPI registration with
an `opcode` and `op_param`. Upstream Linux added `IORING_SEND_VECTORIZED`
in 6.17; the vendored header does not date any of these. A kernel from
6.15 up to the first that has them all passes init, and a record or call
that needs a missing one then fails with the kernel's errno at run time,
not with `-ENOSYS` at init.

`tests/integration/uring_refusals` emulates 6.1, 6.11 and 6.14 only, so no
test runs a kernel inside that gap.

Closing it takes an init check that fails on such a kernel: a feature bit
or opcode the newest needed feature arrived with, or a one-time attempt
of that feature (a vectored send or flagged NOP on the fresh ring)
answered `-ENOSYS`. An emulated kernel inside the gap in
`uring_refusals` would pin it.
