# A stream request too large for one slab fails late

Kind: gap
Affects: `src/io/stream.c`, `src/io/engine.c`

`vsr_io_streams_open` accepts a request of up to
`VSR_IO_STREAM_REQUEST_BYTES` (4096). `slab_bytes` can be a single page,
and a request frame needs 8 + 4096 + 24 bytes, more than such a slab holds.
The engine accepts the open and dials. Only `vsr_io_links_send_frame` at
`link_up` refuses the frame with `ELIMIT`, and `requester_send_request`
then ends the stream FAILED.

To close it: refuse the open (or `vsr_io_init`) when the request's frame
cannot fit the link's frame limit.
