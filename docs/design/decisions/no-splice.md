# A FILE stream write is read into pool slabs and sent like buffers, with no splice or pipes

Governs: `src/io/stream.c`, `src/io/stream.h`, `include/vsr-io.h`, `src/io/uring.c`
Formerly: io-design 13, 39

A source serves a FILE stream write by reading the file range into pool
slabs, `stream_chunk_bytes` at a time with fixed-buffer reads. It sends each
slab as a chunk, exactly as it sends a BUFFERS write's chunk. Buffer writes
go zero-copy from the caller's lease.

There is no splice and no pipe. The executor has no `PIPE` and no `SPLICE`
operation, and `file_slots` counts no pipe ends. The slabs of these reads
come from the engine's reserve, which holds the chunk reads of every stream
window (decisions/pool-shares).

Why: One send path serves both write kinds. The executor has two fewer
operations to specify and simulate. The copy is a page-cache read, which
the NIC would do anyway.

Rejected: Splice from the page cache, through a pipe into the socket, for
zero-copy snapshot files. It needs a second send path and `PIPE` and
`SPLICE` in the executor contract and in the simulation, and it saves only a
page-cache copy.
