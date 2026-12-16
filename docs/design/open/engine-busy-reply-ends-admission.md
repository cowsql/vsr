# A BUSY reply ends the client's admission

Kind: bug
Affects: `src/io/loop.c`, `src/io/store.c`

`route_reply` ends a client's admission (`vsr_io_store_replied`) for a REPLY
with any status but OK, BUSY included (decisions/routing-details). The
store clears the entry's in-flight flag and deletes an entry that holds
nothing else, so a new incarnation's place in the client table is given
up. A BUSY client that retries must then be admitted again: the retry
takes a place once more, and `vsr_io_submit` refuses it with `ELIMIT` if
other clients filled the table in between.

The flag is one per client, not one per request. Ending an admission
therefore also ends it for another request of the same incarnation that is
still queued, or that the core holds and has not stored yet, as one waiting
out `batch_delay_ns` is. The BUSY reply is often caused by that very
request. Until the held request is stored its client has no entry, so
`vsr_io_submit` can give the place to another client. If that fills the
table, the APPEND of the held request finds no room and completes `FAILED`,
which fences a healthy replica: the failure decisions/max-clients-admission
says admission prevents. The comment on `vsr_io_submit` in
`include/vsr-io.h` ("backups therefore never exceed theirs") rests on the
same admission, which this breaks. No test drives this.

Still open: should a BUSY reply keep the admission, so a retry keeps its
place? The choice must still let an incarnation that never comes back give
up its place.
