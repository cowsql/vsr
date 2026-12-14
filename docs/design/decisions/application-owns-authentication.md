# Authentication is the application's, with cheap built-ins

Governs: `src/io/link.c`, `include/vsr-io.h`
Formerly: io-design 4

Identity and authorization are the application's concern. The library ships
a cheap built-in and enough flexibility for anything else. The handshake is
a sans-IO state machine per link, with the authenticator as a pluggable
step:

- `VSR_IO_HANDSHAKE_TRUSTED` is built in. The handshake asserts a node
  identity, and CRC32C protects against corruption only. It suits loopback,
  tests, a physically private fabric, or a WireGuard or IPsec underlay that
  authenticates and encrypts below the socket.
- `VSR_IO_HANDSHAKE_EXTERNAL` emits a `VSR_IO_OP_HANDSHAKE` op carrying the
  raw descriptor. The application runs whatever it likes, such as TLS with
  kTLS enabled on the socket, without blocking the loop, and completes the
  op with the node identity.
- `vsr_io_adopt` takes a connection the application dialed and
  authenticated entirely by itself or, with its `HANDSHAKE` flag, a raw
  connection on which the engine runs the configured mode.
- `VSR_IO_HANDSHAKE_KEYED` is reserved for a built-in shared-secret
  challenge-response and is not implemented.

The mode is a cluster-wide policy, and a peer proposing another mode is
refused. The library takes no crypto dependency. Handshake nonces come from
the engine's seeded generator, so the handshake replays under simulation;
they are unique, not secret (decisions/engine-entropy).

Why: threat models differ per deployment. The model is crash-only and
non-Byzantine, so authentication is about keeping outsiders out, and the
right way to do it depends on the network: a trusted fabric needs nothing,
an underlay already authenticates, and TLS belongs to the application's own
stack. A library without crypto has no crypto dependency to carry.

Rejected: built-in TLS, which brings a crypto dependency into the library
while the application can run TLS itself through `EXTERNAL`; a mandatory
keyed handshake, which costs every deployment that already trusts or
secures its network.
