# The engine's listener rebinds its address after a restart

## What it is for

A node that crashes and starts again at once can't listen on its peer address.
The connections of its earlier run hold the port in TCP `TIME_WAIT` for up to
about a minute. The engine's listener binds without `SO_REUSEADDR`, so its
setup fails with `EADDRINUSE`. The engine retries it after its backoff, as
`include/vsr-io.h` says of `vsr_io_options.listen`, but peers can't reach the
node until then. Under the Jepsen kill fault this kept a restarted kv server
from rejoining.

Pull request #369 worked around it in `examples/kv-server.c`. kv now opens its
own peer listener with `SO_REUSEADDR` and passes each accepted socket to the
engine with `vsr_io_adopt`. So the engine's own listener runs in no Jepsen test,
and every other program that uses it still meets the delay. No open problem
records it.

This goal fixes it in the library and puts the example back on the engine's
listener.

## What changes

### 1. The listener chain

The setup chain (`listener_prepare_setup` in `src/io/link.c`) becomes SOCKET,
SETSOCKOPT `SOL_SOCKET`/`SO_REUSEADDR` = 1, BIND, LISTEN, then the first
ACCEPT when one may be armed. The record is linked and skips its success
completion, like the others. `LINK_CHAIN_MAX` and its comment grow with it.

- The option's value is in memory that stays live until the record completes,
  for example in the listener's entry.
- It is for `AF_INET` and `AF_INET6` listeners. On `AF_UNIX` it does nothing
  that helps. Whether to issue it there is the builder's choice, said in the
  decision.
- A failed SETSOCKOPT fails the chain like any of its records: the listener
  waits out the backoff and sets up again whole, and only a programming errno
  is fatal (decisions/one-accept-at-a-time). Decide whether a refusal of the
  option itself should instead be skipped, as the `TCP_RTO_MAX_MS` setter is,
  and say why.
- On Linux, `SO_REUSEADDR` doesn't let two live listeners share one address:
  a second engine on the same address still gets `EADDRINUSE`. The decision
  says so, and a test shows it.

### 2. The simulation

`src/sim/net.c` accepts `SO_REUSEADDR` at `SOL_SOCKET` on Internet sockets.
Today it answers `-ENOPROTOOPT`, which would fail every listener in the
simulated tests. If the simulation models no `TIME_WAIT`, it says so, and the
option changes nothing else there. Whether to model `TIME_WAIT` is the
builder's choice. A real-kernel test is what the goal needs (part 4).

### 3. The example goes back

`examples/kv-server.c` passes its peer address to the engine in
`vsr_io_options.listen` again, and loses its own peer listener, its ACCEPT
records, the `OWNER_PEERS` tag and its `vsr_io_adopt` path. The client listener
keeps `SO_REUSEADDR`, since it is kv's own. `FILE_SLOTS` counts the engine's
listener slot again, and its comment is true. `examples/README.md` says that
the engine's listener rebinds after a restart, and no longer describes kv's
peer listener. Any part of `tests/integration/kv_server.c` that tested kv's own
peer listener moves to the engine's tests or goes.

### 4. Tests

- Over the real ring: an engine listens on an address and links with a peer.
  The connection closes from the listening side so the port is left in
  `TIME_WAIT`, and the engine closes. A new engine on the same address links
  with the peer again within the link bound of `docs/design/io/link.md`, not
  after the backoff. Without the option, the same test shows `EADDRINUSE` in
  `vsr_io_stats.waiting` (show this once and report it; it need not stay in
  the test).
- A second engine on an address that a live engine listens on still gets
  `EADDRINUSE`.
- `tests/unit/link.c`: the chain's records, flags and order, and its failure
  and retry.

### 5. Documents

`include/vsr-io.h` (`listen`), `docs/design/io/link.md` ("Descriptors and
listeners" and its tests), decisions/one-accept-at-a-time (the chain), and
`docs/design/sim.md` if the simulation changes. A short decision records the
rule and the reason, per `DESIGN.md`.

## What doesn't change

- The handshake, links, dialing and their bounds.
- `vsr_io_adopt` and caller-owned listeners.
- The Jepsen test and its workflows. The fault job runs on this pull request,
  since it touches `examples/`, and its kill runs then use the engine's
  listener.

## How to check it

- `make check` in the sanitized build, `make format-check`, `tools/docs check`.
- `examples/kv-loopback`, with its kill and recovery scenes.
- The hosted fault job, whose kill runs must pass with the engine's listener.
  It starts only once the pull request is open, when the landing begins: don't
  hold the landing to wait for it.
- `grep` finds no peer listener of kv's own in `examples/`.

## If something else turns up

A defect found in the library beyond this one isn't fixed here: record it in
`docs/design/open/` and say so first in the result.
