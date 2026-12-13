# An EXTERNAL inbound link cannot carry a stream

Kind: gap
Affects: `src/io/link.c`, `include/vsr-io.h`

An inbound link learns its purpose from the peer's HELLO. In EXTERNAL mode
the caller's protocol replaces the HELLO exchange. The link learns its node
from `vsr_io_handshake_done`, but that struct has no purpose field.
`vsr_io_links_handshake_done` therefore leaves the link with the PEER
purpose that `listener_accepted` gave it.

A stream connection that arrives at an EXTERNAL listener is taken as a peer
link, and its stream frames close it with `-EPROTO`. Library streams
(snapshot fetches) therefore work only over TRUSTED listeners or over links
the requester dials. The unit tests run their EXTERNAL streams over peer
links.

To close it: add a purpose to the handshake completion and have
`vsr_io_links_handshake_done` apply it.
