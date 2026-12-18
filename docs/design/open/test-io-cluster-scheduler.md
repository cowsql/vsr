# The seeded I/O scheduler runs no client library, membership change or read barrier

Kind: gap
Affects: `tests/fuzzy/iocluster.c`, `tests/fuzzy/iocluster.h`

`tests/fuzzy/iocluster` ([iocluster.md](../iocluster.md)) explores schedules
of real engines, cores and stores from a seed. Three things a deployment
does are outside what it draws:

- **Clients.** Its clients are its own: each submits through a node's
  local API with one request outstanding, and keeps nothing across a
  crash. Nothing runs the client library (`vsr-client.h`) against real
  engines: its lanes, its routing by advertised primary and epoch, its
  retries and its own crashes with and without persisted state. Flag
  `256` is kept for them.
- **Membership changes.** Every run keeps its seed membership in epoch 0:
  no RECONFIGURE, learner, witness or replaced member. Flag `32` is kept for
  them, with the core scheduler's meaning.
- **Read barriers.** No READ is asked, so no `READ_READY` fence is checked
  against the history. Flag `64` is kept for them.

Its oracles would grow with them: exactly once per client lane, the
key-value state of `examples/kv.c` showing each command once,
linearizability of what the clients observe, and every READ fence
satisfying its barrier.

What would close it: each of these as a family of iocluster, under its kept
flag, in `make check` with a small default seed count.
