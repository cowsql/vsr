# An adopted link without HANDSHAKE always counts as dialed by this engine

Kind: gap
Affects: `src/io/link.c`, `include/vsr-io.h`

`vsr_io_adopt` with flags 0 takes a connection the caller authenticated by
itself. The call has no direction, and `vsr_io_links_adopt` gives the link
`VSR_IO_OUTBOUND` whether the caller dialed the socket or accepted it.

The carrier rule (decisions/carrier-link-rule) prefers the link dialed by
the lower node identity, and both ends must agree on which that is. When
both ends adopt their sockets with flags 0, each counts the link as its own
dial. With one link per node pair both still pick it. With two, such as a
simultaneous dial through the caller's channel, the two ends may elect
different carriers. Each end then sends on its own carrier and receives on
the other link, so neither link falls idle and both stay open. Delivery is
still correct, since either link is authorized for the node.

The same direction also decides the backoff: a failed takeover of such a
link backs the node off as a failed dial.

To close it: let a flags-0 adopt say which side dialed, for example by
allowing `VSR_IO_ADOPT_OUTBOUND` without `HANDSHAKE`, or say in
`vsr-io.h` that the caller should adopt only the sockets it dialed.
