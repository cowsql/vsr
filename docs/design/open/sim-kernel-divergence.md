# The simulation answers differently from Linux within the contract

Kind: gap
Affects: `src/sim/exec.c`, `src/sim/disk.c`, `src/sim/net.c`, `src/sim/sim.h`, `tests/integration/executor_conformance.c`

The conformance and smoke logs print where Linux 7.2.6 and the simulation
answer differently. They record these answers and do not check them. The
engine depends on neither answer today, so the simulation is left as it
is. Code that starts to depend on one must handle the kernel's answer,
which the simulation will not exercise:

- CANCEL of a disk record: the simulation never cancels disk work. The
  CANCEL ends `-EALREADY`, and the record completes. The kernel cancels a
  write it queued for a worker and had not started: a 1 MiB buffered write
  on btrfs ended `-ECANCELED`, its CANCEL 0. The engine cancels only socket
  records, by `user_data`.
- CANCEL `BY_FD` without `ALL`: the simulation cancels the earliest match,
  the kernel the later of two receives. The contract leaves the choice
  open, and the engine never cancels by descriptor.
- `update_buffer` of a region that a pending record uses: `-EBUSY` in the
  simulation. On the ring it returns 0, and the kernel keeps the old
  registration until the record completes
  (decisions/executor-conformance-cases). The engine registers its pool
  region at init and a replica's tail region when the replica opens. It
  clears the tail region, ignoring the result, only when the replica is
  removed, after every store record of the replica completed.
- Misaligned `O_DIRECT` reads: btrfs and tmpfs serve them buffered, while
  the simulation refuses them with `-EINVAL`, as ext4 and XFS do. The engine
  aligns everything.
- Short sends: their length depends on socket buffers. A 4096-byte
  `SO_SNDBUF` gave 6144 of 8 MiB on the ring; the simulation gives 262144
  (`VSR_SIM_SOCKET_BUFFER`). Only shortness is contract. As a result, a
  stream source's END reaches the simulated kernel before an early loss, and
  keeps its status (decisions/stream-early-ends). A test of a source's
  CANCELLED or RETRY must keep the source open (`hold`).

Each item closes when the simulation models the kernel's answer, or when
the contract pins one answer and both executors give it.
