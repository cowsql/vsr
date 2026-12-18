# The ready-made loop can hold a completion behind a request that waits for it

Kind: bug
Affects: `src/io/loop.c`, `include/vsr-io.h`, `tests/lib/io_world.c`, `tests/fuzzy/iocluster_clients.c`

Seen in `tests/lib/io_world`, whose loop keeps its events as `vsr_io_run` does;
for `vsr_io_run` itself it follows from the code, and no test keeps it.

How it shows: a primary stops for good, with no failure and nothing in
`waiting`, while its caller holds the COMPLETE of an APPLY it has executed.

Why it happens: `vsr_io_submit` takes a prefix of the events it is offered, in
order. A COMPLETE has a ring of its own there, so that it is "never stuck behind
requests" (decisions/caller-event-rings), but the events that the call did not
take have none. `run_submit` keeps them in one array, in order, and
`submit_pending` of `io_world` does the same. So:

1. every route of the core (`pending_requests`) holds a request that waits for
   the APPLY;
2. the `events` ring is full of further requests, and the next one, refused with
   `AGAIN`, heads the caller's array;
3. the COMPLETE of the APPLY comes after it in the array, and is not offered
   until the request is taken, which takes a free route.

docs/vsr-api.md "Driving the core" has an adapter reorder its queue when a
blocked proposal precedes a needed completion. `include/vsr-io.h` doesn't say so
for a caller's own loop: it has the events not consumed submitted again after
the next poll.

To see it: let `takes` in `tests/fuzzy/iocluster_clients.c` accept a send
whenever the member is up. Then
`./tests/fuzzy/iocluster 11 1 200 quiet 1951`, whose `pending_requests` is 1,
leaves member 4's caller with 173 events in its array, and runs out of leases.
`takes` keeps the programs from filling the ring.

What would close it: `vsr_io_submit` that goes on past a REQUEST, CLIENT_QUERY
or READ it can't take to the COMPLETEs after it, or a loop, in `vsr_io_run` and
in `io_world`, that offers COMPLETE and STOP first, and a line in `vsr-io.h` that
tells a caller's own loop to. Then `takes` needs no such limit.
