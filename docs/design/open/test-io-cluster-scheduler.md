# No seeded scheduler drives the I/O layer's engines

Kind: gap
Affects: `tests/lib/io_world.c`, `tests/lib/io_world.h`

The core has a seeded scheduler (`tests/fuzzy/cluster`) that picks every
action from a seed and checks safety after each one. The engines, stores
and links have no counterpart. The tests over `tests/lib/io_world`
(`tests/integration/engine`, `streams`, `snapshots`, `crash_points`,
`restart`, `uring_faults` and `tests/regression/compare_load_order`) are scripted
scenarios: the seed varies the simulated world's latencies and faults, but
the test chooses every crash, request and membership change. Nothing explores schedules of
engine-level faults, and nothing runs the client library (`vsr-client.h`)
against real engines.

What would close it is a seeded program over engines, for example a
`tests/fuzzy/iocluster` taking the core scheduler's arguments (`SEED COUNT
STEPS [trace|quiet] [PROFILE] [SEEDS]`), with:

- three to five replicas and, with flag `32`, up to two learners, each an
  engine on its own node of one simulated world, running the examples'
  key-value application (`examples/kv.c`) through the forwarded ops;
- client nodes built on `vsr-client.h` that submit through each node's
  local API, with simulated latency;
- the profile flags of `tests/README.md` where their meaning carries over
  (`1`, `2`, `4`, `8` with torn writes at block granularity, `16` as disk
  faults, `32`, `64`), plus `128` for network faults (drop, corrupt,
  reset, split, delay) and `256` for client crashes with and without
  persisted state.

Its oracles, after every harness action:

- exactly once per client lane: every EXECUTED reply's op is unique per
  lane, and the key-value state shows each command once;
- linearizability of the history the clients observe, checked against the
  key-value model;
- every replica's state identical at equal applied positions;
- after a crash with torn writes, every transaction the engine reported
  durable to the core before the crash is recovered;
- once faults stop, every member converges, as the core scheduler defines
  it.

That program, run under `make check` with a small default seed count,
would close this record.
