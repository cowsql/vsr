# No store-only executor with IOPOLL for polled NVMe access

Kind: gap
Affects: `src/io/uring.c`, `include/vsr-io.h`

The io_uring executor never creates an IOPOLL ring, because IOPOLL rings
cannot serve sockets (`include/vsr-io.h`, `struct vsr_io_uring_options`).
The store's reads and writes therefore complete through interrupts, even on
an NVMe device that could be polled.

An engine may hold more than one executor. A second, store-only executor
over an IOPOLL ring (`IOPOLL` or `IOPOLL|HYBRID_IOPOLL`), with the store's
records routed to it, would close this. Nothing needs it yet
(decisions/deferred-features).
