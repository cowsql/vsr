# A REQUEST the core refuses at the step keeps its client-table place

Kind: bug
Affects: `src/io/loop.c`, `src/io/store.c`

Found by reading the code; no test reproduces it yet.

`vsr_io_submit` admits a REQUEST before it queues it
(`vsr_io_store_admit`, decisions/max-clients-admission). For an
incarnation the client table does not know, admission inserts an entry
with its in-flight flag set. Only two things clear the flag: indexing the
request, or a REPLY whose status is not OK (`route_reply` calls
`vsr_io_store_replied`; decisions/admission-in-flight-flag).

`vsr_io_submit` checks only that the REQUEST has data and a nonzero client
id. The core validates the rest at its step, and refuses a malformed
REQUEST with `EINVAL` or `ELIMIT`: a nonzero `reserved`, a body past the
limits, a RECONFIGURE naming more members than `VSR_MAX_MEMBERS`. The step
loop then drops the event (`drop_invalid`): it returns the caller's lease
through a RELEASE op and sends no REPLY (open/engine-refused-request-no-reply).
Nothing is indexed and nothing calls `vsr_io_store_replied`, so the entry
stays in flight.

Each new incarnation whose first REQUEST the core refuses therefore keeps
a client-table place for as long as the replica runs, unless the same
incarnation later gets a request indexed or a non-OK REPLY. A client, or
many short-lived ones, sending malformed requests under fresh client ids
fills the table, and from then on `vsr_io_submit` answers every new
client's REQUEST with `ELIMIT`. REQUESTs refused by a stopping core take
the same path, but detach closes the store, so they do no harm.

It would close if `drop_invalid` ended the admission of a dropped REQUEST
(`vsr_io_store_replied` for its client), as a non-OK REPLY does. An
engine-made `INVALID` REPLY routed through `route_reply` would close it
too. A test would submit a REQUEST with a nonzero `reserved` from a new
client id to an engine whose `max_clients` is 1, poll until its RELEASE
op, then expect a second client's REQUEST to be admitted.
