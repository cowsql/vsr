# Opening an open incarnation is EINVAL; an exhausted counter is ELIMIT

Governs: `src/client/client.c`, `include/vsr-client.h`, `tests/unit/client.c`
Formerly: io-design 55

`vsr_client_open` of an incarnation already open returns EINVAL.
`vsr_client_begin` returns ELIMIT when the lane's request counter is
exhausted; the counter never wraps. Both are documented in `vsr-client.h`.
The client computes CRC32C with the I/O layer's shared implementation,
`src/io/crc32c`.

Why: the behaviours existed and were undocumented. One CRC implementation
serves the whole library.

Rejected:

- A second CRC implementation in the client: two copies of one function.
- A silent wrap of the counter: a reused request number under the same
  incarnation would break deduplication.
