# IOPOLL, RECV_ZC, the keyed handshake, index records, block devices and TLS helpers are deferred

Governs: `include/vsr-io.h`, `src/io/link.c`, `src/io/store.c`
Formerly: io-design 23

The first version leaves out these, each an addition behind an existing
seam:

- a store-only ring with IOPOLL for polled NVMe access;
- zero-copy receive (`RECV_ZC`), which needs NIC support for header and
  data split;
- the keyed handshake, `VSR_IO_HANDSHAKE_KEYED`: a shared-secret
  challenge-response with an optional per-frame MAC. The mode is reserved
  and not implemented. The engine's entropy is unique, not secret
  (decisions/engine-entropy), so this handshake must draw its secret nonces
  from an entropy pool the loop refills, never from the executor mid-step;
- index records to shorten recovery of very large retained logs;
- block devices: the store's layout at a fixed size, plus a metadata area
  for the per-checkpoint client tables;
- TLS helpers. TLS plugs in through `VSR_IO_HANDSHAKE_EXTERNAL` or
  `vsr_io_adopt`, with kTLS on the socket.

Why: each is an addition behind an existing seam, and none is needed for the
first version.

Rejected: including them now. Each would add code, contract and tests with
no user yet.
