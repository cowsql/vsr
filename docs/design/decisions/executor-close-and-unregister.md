# CLOSE cancels nothing, and a pending record keeps its object alive

Governs: `src/io/uring.c`, `tests/lib/uring_executor.c`, `src/sim/exec.c`, `src/sim/net.c`, `src/sim/sim.h`, `tests/integration/executor_conformance.c`, `tests/unit/pool.c`, `tests/unit/sim_world.c`
Formerly: 58

On both executors:

- `CLOSE` never completes the records pending on the descriptor. They keep
  the underlying object alive until they complete or are cancelled; the
  engine cancels them itself (decisions/detach-and-close).
- A pending `ACCEPT` does not terminate because its listener was closed.
- Unregistering a buffer ring with receives pending on it is allowed; those
  receives terminate with `-ENOBUFS` at their next delivery.
- `update_file` and `update_buffer` before the table's registration return
  `-EINVAL`.
- In the simulation, a parked socket record holds a reference to its
  socket, as a disk record does to its file.

Why: these are io_uring's semantics (a pending request holds its file), and
the engine never relies on a close cancelling anything.

Rejected:

- Close-cancels in the simulation: the two executors would differ, and the
  engine would come to rely on behaviour the kernel does not have.
- `-EBUSY` on unregistering a buffer ring with pending receives: the kernel
  allows it.
