# A failed fetch keeps receiving the stream until its END

Kind: gap
Affects: `src/io/snapshot.c`, `src/io/stream.c`

When a fetch's verification or its local write fails, the reader enters
`STAGE_FAILED`. `vsr_io_snapshots_stream_data` then completes each later
chunk and drops it at once. The fetch ends only at the stream's END,
because the requester has no early abort of a library stream
(`vsr_io_streams_close` takes only the source's side). The clients
files are small, so the waste is bounded.

To close it: let the requester abort a library stream, and abort it when
the fetch fails.
