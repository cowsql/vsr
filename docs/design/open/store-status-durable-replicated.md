# `vsr_io_store_status.durable` counts SYNCs only

Kind: gap
Affects: `src/io/store.c`, `include/vsr-io.h`

`include/vsr-io.h` describes `durable` as the last flushed transaction.
The store sets it only when a SYNC completes, and at recovery. In
replicated mode the core issues no SYNC, so `durable` stays at the
sequence recovery found (0 for a new log) even though the store flushes
every `flush_interval_ns`. The same `durable` is the `flushed` written in
each record header and the durable floor written in each segment header,
so in replicated mode those stay low too, and recovery's check that no
flushed tail was lost (decisions/durable-floor) covers less than the
store flushed. The unit tests
read the store's own `flushed` instead.

To close it: add a status field for the flushed sequence, or have
`durable` follow `flushed`, so that a caller can see durability in
replicated mode.
