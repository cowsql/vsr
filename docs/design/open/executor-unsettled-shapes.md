# The executor contract leaves some record shapes open, and the executors differ on them

Kind: gap
Affects: `src/io/uring.c`, `tests/lib/uring_executor.c`, `src/sim/exec.c`, `src/sim/net.c`, `tests/integration/executor_conformance.c`

The contract in `docs/design/io/uring.md` does not say what these records
complete with, and no conformance row checks them:

- `LINK` on a multishot receive or accept. The simulation completes it
  `-EINVAL` (`start` in `src/sim/exec.c`). The ring translates it and lets
  the kernel answer.
- `PEEK` on a multishot receive. The simulation completes it `-EINVAL`
  (`start_recv` in `src/sim/net.c`). The ring sets `MSG_PEEK` on the
  multishot receive and lets the kernel answer.
- `FIXED_BUFFER`, `BUFFER_SELECT` or `DIRECT` on an opcode that does not
  take them. The ring refuses them at translation with `-EINVAL`. The
  simulation has no such check: it does not refuse `DIRECT` or
  `FIXED_BUFFER` on, for example, a NOP.
- `TIMEOUT_UPDATE` with `addr2` NULL. The ring refuses it at translation
  with `-EINVAL`; the simulation completes it `-EFAULT` (`src/sim/exec.c`).
- A batch with `count > 0` and `sqes` NULL. `submit_and_wait` returns
  `-EINVAL` on the ring and `-EFAULT` in the simulation.

The engine builds none of these shapes, so nothing depends on the answers
today. A caller's own records could.

Closing it takes one answer per shape in the contract, a conformance row
for each, and the executor that differs changed to give it.
