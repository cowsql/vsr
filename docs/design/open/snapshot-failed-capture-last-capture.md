# A capture whose caller half fails still moves `last_capture`

Kind: gap
Affects: `src/io/snapshot.c`, `src/io/store.c`

A CAPTURE has two halves: the module's clients file and the caller's own
image. When the file is complete, `writer_finish` calls
`vsr_io_store_capture_end`, which moves the store's `last_capture` to the
capture's id. If the caller's half then fails, `capture_settle` discards
the file and unlinks it, but `last_capture` still names it. This is
harmless: the core never publishes an id whose CAPTURE failed, and the
next capture moves `last_capture` again.

To close it: call `vsr_io_store_capture_end` only once both halves are
OK, and with a zero id otherwise.
