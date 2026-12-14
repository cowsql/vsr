# A BUSY reply ends the client's admission

Kind: question
Affects: `src/io/loop.c`, `src/io/store.c`

`route_reply` ends a client's admission (`vsr_io_store_replied`) for a REPLY
with any status but OK, BUSY included (decisions/routing-details). The
store clears the entry's in-flight flag and deletes an entry that holds
nothing else, so a new incarnation's place in the client table is given
up. A BUSY client that retries must then be admitted again: the retry
takes a place once more, and `vsr_io_submit` refuses it with `ELIMIT` if
other clients filled the table in between.

Still open: should a BUSY reply keep the admission, so a retry keeps its
place? The choice must still let an incarnation that never comes back give
up its place.
