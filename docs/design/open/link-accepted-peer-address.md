# An accepted or adopted link does not know its peer's address

Kind: gap
Affects: `src/io/link.c`, `include/vsr-io.h`

Only a dialed link and a stream link copy their node's address into
`link->peer`. The listener's ACCEPT passes no address buffer, and
`vsr_io_links_adopt` records none, so `link->peer` stays zeroed on every
accepted and every adopted link. This has two effects:

- The HANDSHAKE op of an EXTERNAL inbound link, or of a link adopted with
  `VSR_IO_ADOPT_HANDSHAKE`, gives the caller an empty
  `vsr_io_handshake.peer`. The caller has to ask the descriptor itself.
- With `options.nodelay`, the engine uses the dialed peer address to skip
  `TCP_NODELAY` for `AF_UNIX`; it still tries the record and ignores its
  result on accepted and adopted sockets (decisions/tcp-nodelay). Their
  socket family is tracked separately for the RTO cap
  (decisions/peer-retransmission-bound).

To close it: record the peer address at accept and adoption, or say in
`vsr-io.h` that an inbound or adopted handshake carries no peer address.
