# A source queues stream_window writes and spends one window unit per chunk

Governs: `src/io/stream.c`, `src/io/stream.h`, `include/vsr-io.h`, `tests/unit/stream.c`
Formerly: 95

- Up to `stream_window` STREAM_WRITE events queue per source stream.
  Beyond that, `vsr_io_streams_write` is `AGAIN`: resubmit after a
  STREAM_WRITTEN.
- Queued writes are chunked in order.
- Every chunk, FILE or BUFFERS, is one unit of the window, so at most
  `stream_window` chunk reads or sends are in flight.
- A BUFFERS chunk takes at most `stream_chunk_bytes` and 64 non-empty
  spans (`VSR_IO_STREAM_CHUNK_VECTORS`); empty spans are skipped.
- A zero-length write is WRITTEN in its turn. A zero-length chunk is
  consumed without a DATA op.

Why: One unit per BUFFERS write would leave its send vectors unbounded: a
fragmented blob could never fit the link's 128 vectors and would wait on
`EBUSY` forever. It would not bound the sends in flight either. Refusing a
write while another is being chunked would idle the link between writes.

Rejected:

- One unit per BUFFERS write: unbounded vectors and sends (above).
- `AGAIN` while a FILE write is being chunked: the link idles between
  writes.
