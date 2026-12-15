# Opening an open incarnation is EINVAL; an exhausted counter is ELIMIT

Governs: `src/client/client.c`, `include/vsr-client.h`, `tests/unit/client.c`
Formerly: 55

`vsr_client_open` of an incarnation already open returns EINVAL.
`vsr_client_begin` returns ELIMIT when the lane's request counter is
exhausted; the counter never wraps. Both are documented in `vsr-client.h`.
The client computes its export image's CRC32C with the I/O layer's shared
implementation, `vsr_io_crc32c` in `src/io/crc32c.h`.

Why: a second lane on an open incarnation would put two requests in flight
under one identity, so it is a bad argument; the end of the counter is a
capacity limit, and only closing the lane and opening a fresh incarnation
gets past it. One CRC implementation serves the whole library.

Rejected:

- A second CRC implementation in the client: two copies of one function.
- A silent wrap of the counter: a reused request number under the same
  incarnation would break deduplication.
