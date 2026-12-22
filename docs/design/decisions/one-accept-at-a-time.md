# A listener retries its failures and keeps one ACCEPT in flight, armed only with a free link entry

Governs: `src/io/link.c`, `src/io/link.h`, `tests/unit/link.c`, `tests/integration/engine.c`

A listener's failures are classified (decisions/errno-classes):

- **During setup**: the chain `SOCKET`, `SETSOCKOPT` on Internet sockets
  (decisions/listener-address-reuse), `BIND`, `LISTEN` and its first
  `ACCEPT`, or no engine file slot for the socket, which counts as
  `-ENFILE`. Only the chain's last record completes on success, so a
  failure can't say which record failed. A shortage or an environment
  errno makes the whole setup again after the engine's backoff, from a new
  `SOCKET`. The failed chain's file slot is cleared
  (`vsr_io_engine_slot_clear`), and the retry allocates one.
- **A later `ACCEPT`** that ends with an error: a shortage or an
  environment errno arms the `ACCEPT` again after the backoff, on the same
  socket. `-ECONNABORTED` (a peer gone before the accept) and `-ECANCELED`
  re-arm at the next prepare.
- A programming errno, during setup or later, stops the engine
  (`vsr_io_stats.failure`), and the listener closes its socket and ends.
- An environment errno is the listener's `waiting` until its next setup or
  `ACCEPT` succeeds; a shortage never shows. Each listener counts its own
  failures in a row, and a success starts the backoff over.
- The retry waits on the listener's `LISTEN` deadline, with no record in
  flight. Shutdown disarms the deadline: a listener whose setup waits ends
  at once, and one whose `ACCEPT` waits closes its socket.

The `ACCEPT` is single-shot. A listener has one in flight, which delivers
one connection, and arms the next only at a prepare that finds a link
entry free and no accepted descriptor waiting in `orphans` for its `CLOSE`.
A setup that finds no free entry ends its chain at `LISTEN`, without
`SKIP_SUCCESS`, and the `ACCEPT` follows at a later prepare. The same
rule applies if only four records fit an Internet setup, so even a
minimum batch has room to provide buffers and finish binding the listener. Meanwhile the
kernel's backlog holds the connections. Each `ACCEPT` takes a `LISTEN` slot
of its own.

So an accepted descriptor finds no entry only when a dial took the last
one between the `ACCEPT`'s arming and its completion, or when the engine is
closing. It is parked in `orphans` and closed by the next prepare, and no
listener arms its `ACCEPT` until then. `orphans` therefore holds at most
one descriptor per listener, `VSR_IO_LISTENERS_MAX` (8) of its 16
entries, and the code asserts that bound instead of forgetting a
descriptor.

Why:

- A shortage passes by itself, and an environment fault, such as an
  address still in use, ends when an operator acts. A listener that stops
  the engine for either stops every replica on it, while the engine's own
  dials still link it to its peers.
- Which record of a failed chain failed is unknown, so only a whole setup
  is known to retry what failed; the socket the chain may have made is
  released by the slot's clear.
- A multishot `ACCEPT` posts any number of connections between two
  prepares, and the module is sans-IO: it can't close a descriptor
  without a record, so with the link table full each one past the orphan
  table leaked for the life of the process. A connection flood against a
  full table could use up the process's descriptors. One `ACCEPT` at a
  time, armed only with a free entry, bounds the accepted descriptors that
  can find none by the listener count, and leaves the rest queued in the
  kernel's backlog, which the kernel bounds.

Rejected:

- Keeping the multishot `ACCEPT` and cancelling it when the table fills:
  accepts still race the cancel, so the orphan table would need a bound
  the kernel doesn't give.
- Sizing `orphans` to the completion batch: a caller's own loop may reap
  any number of completions between two prepares.
- Retrying a failed setup from where it failed: the completion doesn't say
  which record failed.
- Fatal setup failures (the earlier rule): one `ENOMEM` or a lingering
  `EADDRINUSE` stopped every replica on the engine.
