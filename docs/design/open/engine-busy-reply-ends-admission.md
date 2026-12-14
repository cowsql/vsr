# A BUSY reply ends the client's admission

Kind: question
Affects: `src/io/loop.c`, `src/io/store.c`

`route_reply` ends a client's admission (`vsr_io_store_replied`) for a REPLY
with any status but OK, BUSY included (decisions/routing-details). A BUSY
client that retries is admitted again. Each retry then costs one more
client-table check, but takes no place in the table.

Still open: should a BUSY reply keep the admission, so a retry skips the
check? The choice must still let an incarnation that never comes back give
up its place.
