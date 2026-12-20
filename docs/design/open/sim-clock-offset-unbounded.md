# A simulated node clock can reach VSR_NO_DEADLINE

Kind: gap
Affects: `src/sim/world.c`, `include/vsr-sim.h`

`include/vsr-sim.h` promises that an executor's `now` stays below
`VSR_NO_DEADLINE` (`UINT64_MAX`). In the simulation a node's clock is the
world clock plus an offset drawn from `[0, offset_max_ns]`, added with
saturation (`vsr_sim_node_now`). `vsr_sim_create` and `vsr_sim_set_faults`
accept any `offset_max_ns`, so with an offset near `UINT64_MAX` a node's
`now` returns `UINT64_MAX`. Passing that value as the current time to
engine poll or prepare returns `VSR_EINVAL`.

No test or harness sets such an offset. Two ways would close it: refuse an
`offset_max_ns` that leaves no room, or bound the sum below
`VSR_NO_DEADLINE`. Either way, the header should say which.
