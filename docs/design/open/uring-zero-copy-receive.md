# No zero-copy receive

Kind: gap
Affects: `src/io/uring.c`, `include/vsr-io.h`

Received bytes are copied by the kernel into provided buffers from the
engine's pool. The executor has no record kind for io_uring's zero-copy
receive (`RECV_ZC`), though the vendored UAPI header carries its definitions
(`src/io/uapi/io_uring/zcrx.h`). `RECV_ZC` needs a NIC that splits headers
from data, and was deferred because nothing needs it yet
(decisions/deferred-features).

Closing it takes a zero-copy receive record in the executor contract,
served by the ring when the NIC supports it, and a way for the engine to
hand the received areas back.
