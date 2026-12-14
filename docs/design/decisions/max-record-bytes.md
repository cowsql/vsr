# A record's size bound comes from the core limits, and a cold LOAD reads one slab at a time

Governs: `src/io/store.c`, `src/io/codec.c`, `src/io/codec.h`, `src/io/cursor.c`
Formerly: 37

`max_record_bytes` is computed from the core limits: the largest record
any transaction within them produces (`vsr_io_codec_record_limit`).
`vsr_io_store_check` requires a record to fit one slab with two blocks of
alignment to spare, and one segment after its header.

A cold LOAD reads the block-aligned range covering its records into one
pool slab with one read. The batch is cut where it would exceed the slab,
leave the segment, or reach a record whose write has not completed. Each
replica has at most one cold read in flight.
The wire decoder and the record reader share the boundary-aware cursor.

Why: the sizes derive from limits the deployment already fixes. One cold
read at a time keeps the pool bound simple.

Rejected:

- Multi-slab reads: a record bound by one slab needs none, and they would
  complicate the pool bound.
- Per-replica read parallelism: it loses the simple pool bound that one
  read at a time gives.
