# The stream module hands library streams to the snapshot module through three calls

Governs: `src/io/snapshot.c`, `src/io/snapshot.h`, `src/io/stream.c`, `src/io/stream.h`
Formerly: io-design 98

The stream module calls the snapshot module directly:

- `vsr_io_snapshots_serve(io, stream, request)` is called at the request
  frame with the decoded library request. It returns `OK` to serve: it
  sets `streams[stream].replica`, and the module feeds the file as one
  FILE write and a CLOSE through the stream's write and close calls, with
  `vsr_io_streams_handle` (decisions/snapshot-serving). Any other status
  ends the stream with that status.
- `vsr_io_snapshots_stream_data` takes a DATA op id. The module completes
  it with `vsr_io_streams_data_done` once its bytes were used.
- `vsr_io_snapshots_stream_end` is told of the end of both sides of a
  library stream. The served side closes its file slot then.
- A served library stream gets no WRITTEN.

Why: The stream module owns the window, so a library chunk must be
completed like a caller's. The served side needs the end to release its
file.

Rejected: A callback table in `vsr_io_streams`: indirection for a single
client, the snapshot module.
