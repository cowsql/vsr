# The fault wrapper does not shorten every record kind

Kind: gap
Affects: `tests/lib/faulty_executor.c`, `tests/integration/uring_faults.c`

`tests/lib/faulty_executor.c` never injects these faults:

- short counts on vectored or zero-copy SENDs. `shortenable` takes only a
  plain SEND, and the engine's send path is vectored, so the engine never
  sees an injected short send;
- short counts on READV and WRITEV, which only get `-EIO`, nor on multishot
  or `BUFFER_SELECT` receives. `admit` shortens only READ and WRITE;
- submission-side faults (shortened requests, injected CANCELs) in a batch
  over `FAULTY_EXECUTOR_BATCH` (256) records, which is forwarded uncopied.

So `tests/integration/uring_faults` cannot exercise the engine's partial
vectored send or a short vectored file transfer.

Trimming the vector count or the last vector's length of a vectored SEND,
READV or WRITEV would close the main gap. So would a whole-unit short count
on READV and WRITEV, like READ and WRITE get. Each new fault needs a
conformance row in `faulty_rates`.
