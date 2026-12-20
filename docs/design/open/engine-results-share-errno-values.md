# vsr_io_init and vsr_io_attach return codes that mean two things

Kind: bug
Affects: `include/vsr-io.h`, `include/vsr.h`, `src/io/engine.c`

`vsr_io_init` and `vsr_io_attach` return an `enum vsr_result` for what the
caller got wrong, or a negative errno from the executor's calls. The two
ranges overlap: `VSR_EINVAL`, `VSR_ELIMIT` and `VSR_EBUSY` are -1, -2 and -3,
and so are `-EPERM`, `-ENOENT` and `-ESRCH` on Linux.

A caller that gets -1 can't tell malformed options from a registration that
the kernel refused with `EPERM`, so it can't choose between fixing its options
and reporting the machine. `examples/kv-server.c` (`registered`) reports
both possible causes for an ambiguous init or attach result.

The simulation avoids this: its calls return negative errnos only
(decisions/sim-errors-and-advance). open/link-handshake-no-node-error is the
same overlap in a stored status.

To close it: give these calls one vocabulary, or return the executor's errno
apart from the result, and test a caller's view of a registration that fails
with `EPERM`.
