# An EXTERNAL inbound link cannot carry a stream

Kind: gap
Affects: `src/io/link.c`, `include/vsr-io.h`

An inbound link learns its purpose from the peer's HELLO. In EXTERNAL mode
the caller's protocol replaces the HELLO exchange. The link learns its node
from `vsr_io_handshake_done`, but that struct has no purpose field.
`vsr_io_links_handshake_done` therefore leaves the link with the PEER
purpose that `listener_accepted` gave it. An adopted link is PEER too.

Every stream link is dialed by the requester (`vsr_io_links_open_stream`)
and accepted by the source. In EXTERNAL mode the source takes it as a peer
link, and the requester's first stream frame closes it with `-EPROTO`. No
library stream (snapshot fetches included) therefore works between
EXTERNAL engines; streams work only in TRUSTED mode. No test runs a stream
in EXTERNAL mode: `test_external` in `tests/unit/engine.c` only notes the
limit.

To close it: add a purpose to the handshake completion and have
`vsr_io_links_handshake_done` apply it.
