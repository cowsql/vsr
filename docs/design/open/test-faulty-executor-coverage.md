# The fault wrapper does not shorten every record kind

Kind: gap
Affects: `tests/lib/faulty_executor.c`, `tests/integration/uring_faults.c`

`tests/lib/faulty_executor.c` never injects these faults:

- short counts on vectored or zero-copy SENDs. `shortenable` takes only a
  plain SEND, and the engine's message sends (`src/io/link.c`) are all
  vectored, so the engine never sees an injected short send;
- short counts on multishot or `BUFFER_SELECT` receives. The engine's data
  receives are multishot with `BUFFER_SELECT`; only its plain RECV of a
  connection's preamble can be shortened;
- short counts on READV and WRITEV, which only get `-EIO`. `admit`
  shortens only READ and WRITE. The engine issues no READV or WRITEV, so
  this matters only to other callers of the wrapper;
- any fault on a record of a LINK chain, such as the engine's listener
  setup and its FILES_UPDATE-then-CLOSE;
- submission-side faults (shortened requests, injected CANCELs) in a batch
  over `FAULTY_EXECUTOR_BATCH` (256) records, which is forwarded uncopied.

So `tests/integration/uring_faults` cannot exercise the engine's partial
vectored send.

Trimming the vector count or the last vector's length of a vectored SEND
would close the main gap. A whole-unit short count on READV and WRITEV,
like READ and WRITE get, would close the second. Each new fault needs a
conformance row in `faulty_rates`.
