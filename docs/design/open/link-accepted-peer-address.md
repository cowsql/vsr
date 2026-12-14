# An accepted link does not know its peer's address

Kind: gap
Affects: `src/io/link.c`, `include/vsr-io.h`

The listener's multishot ACCEPT passes no address buffer, so `link->peer`
stays zeroed on every inbound link. This has two effects:

- The HANDSHAKE op of an EXTERNAL inbound link gives the caller an empty
  `vsr_io_handshake.peer`. The caller has to ask the descriptor itself.
- With `options.nodelay`, `link_prepare_nodelay` skips the TCP_NODELAY
  record only for a dialed AF_UNIX peer (decisions/tcp-nodelay). An accepted
  socket does not know its family, so the engine tries the record and
  ignores its result.

To close it: record the peer address at accept, or say in `vsr-io.h` that
an inbound handshake carries no peer address.
