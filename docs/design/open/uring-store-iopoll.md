# No polled path for store I/O on NVMe

Kind: gap
Affects: `src/io/uring.c`, `include/vsr-io.h`

The Linux kit's ring requirements exclude `IOPOLL`: an IOPOLL ring cannot
serve sockets. In a shared ring serving both the store and links, the
store's reads and writes therefore complete through interrupts, even on
an NVMe device that could be polled.

An application can own more than one ring, but the engine has no store-only
IOPOLL or HYBRID_IOPOLL path. Such a path would need rules for routing the
store's records and completions, including ordering and registered resources
across rings. Nothing needs it yet (decisions/deferred-features).
