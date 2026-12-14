# Two sentences of vsr-sim.h say more than the code does

Kind: doc
Affects: `include/vsr-sim.h`

The header is the simulation's public contract, and its comments are code,
which the doc migration does not edit. Two of its sentences disagree with
`src/sim/`:

- "Errors: every int function returns 0 on success or a negative errno".
  `vsr_sim_ready` and `vsr_sim_alive` return 0 or 1, and `vsr_sim_advance`
  returns a count, 0 or -1, as their own comments say. The sentence holds
  for the other `int` functions. Its list of errnos also leaves out
  `-ENAMETOOLONG`, which a path component over 255 bytes gives in the
  inspection functions (`lookup` in `src/sim/disk.c`).
- `vsr_sim_file_read_durable` calls what it returns "the synced prefix".
  It returns each block's durable copy, and zeros where a block has none,
  up to the file's current size. The synced bytes need not form a prefix.

Rewording these two sentences would close it. `docs/design/sim.md`
already states the behaviour.
