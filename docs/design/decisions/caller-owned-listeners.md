# Caller-owned listeners and dialers use a wire magic, PEEK, adopt and LINK_WANTED

Governs: `src/io/link.c`, `include/vsr-io.h`
Formerly: 26

Two arrangements are covered without a second listener mechanism.

- **One port for peers and clients.** Every peer or stream connection
  begins with `VSR_IO_WIRE_MAGIC`. A caller that owns the listener for its
  own clients peeks the first eight bytes with a `PEEK` receive and, for a
  peer, adopts the socket with `VSR_IO_ADOPT_HANDSHAKE`. The peek consumes
  nothing, so the engine runs the configured handshake on the untouched
  stream, magic included.
- **Dialing through the application's own channel.** A caller that must
  dial peers itself, through a proxy or its own authenticated channel,
  records the node with a NULL address. The engine then emits `LINK_WANTED`
  on its backoff schedule instead of connecting, while the node is wanted
  (decisions/authorization-and-dial), and the caller dials and adopts with
  `HANDSHAKE | OUTBOUND`.

`vsr_io_adopt` hands the engine a raw descriptor, which the link takes over
into an engine file slot like a dialed or accepted one; an adopted link
without the `HANDSHAKE` flag establishes when that takeover completes
(decisions/link-descriptor-takeover). The engine's own listeners run plain
single-shot accepts from a fixed table of `VSR_IO_LISTENERS_MAX` entries, as
that record and decisions/one-accept-at-a-time state.

Why: one port serving peers and clients, and dialing through the
application's own channel, are both existing deployments. A magic at the
start of every connection lets a caller tell a peer from a client with one
peek, and adopting a raw descriptor is the one entry point both
arrangements share with the engine's own dialing and accepting.

Rejected: a second listener mechanism inside the library, which duplicates
what the caller's listener already does; passing consumed prefix bytes into
adopt, which a peek makes unnecessary.
