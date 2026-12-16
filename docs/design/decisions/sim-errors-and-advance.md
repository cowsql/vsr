# vsr-sim.h returns negative errnos, and advance counts only real events

Governs: `include/vsr-sim.h`, `src/sim/world.c`, `src/sim/net.c`, `tests/integration/executor_conformance.c`, `tests/unit/sim_world.c`
Formerly: 59

- Every `int` function of `vsr-sim.h` that returns a status returns 0 or
  a negative errno: `-EINVAL` for a bad node or argument, `-ENOENT` for a
  missing path, `-ENOTDIR` and `-EISDIR` for a path of the wrong kind,
  `-ENAMETOOLONG` for a path component over 255 bytes, and `-ENOMEM` from
  create. `vsr_sim_ready` and `vsr_sim_alive` return 0 or 1, and
  `vsr_sim_advance` returns a count, 0 or -1.
- `vsr_sim_restart` of a live node returns a handle with NULL ops.
- `vsr_sim_advance` counts as not pending a cancelled or superseded event,
  a segment a partition or stall holds, an event of a freed connection, a
  record on a hung disk and an event of a crashed node. So it returns -1 once
  nothing real is pending and no live node waits for a deadline or a
  `min_wait_ns`.
- The simulated `LISTEN` records its backlog but does not enforce it.

Why: `VSR_EINVAL` is -1 and collides with `-EPERM`, so one vocabulary of
negative errnos is needed. A cancelled timer must not move the clock. The
backlog has no observable effect the engine depends on.

Rejected:

- Mixed error vocabularies: -1 from the core's codes would read as
  `-EPERM`.
- Enforcing the backlog: simulation for an effect nothing depends on.
