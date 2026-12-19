# Ownership and resource accounting

This page belongs to the [adapter reference](vsr-api.md): what an accepted
event and an emitted operation own, how completions end that, and what the
limits count.

An accepted event with non-NULL data transfers an immutable lease over every
reachable record, array, span descriptor, and payload byte. The event descriptor
itself is borrowed only for the call. The adapter keeps the graph alive until
`RELEASE(lease)`, even if a request has already completed or one send has finished.
Unconsumed events transfer nothing. Shared allocations use distinct lease IDs
and adapter-side reference counts. IDs may be reused only after release is
processed; an event naming an outstanding lease returns `VSR_EINVAL`. Input
graphs may not point into the core arena. RELEASE carries the lease in `arg`,
with zero `id` and NULL `data`. An accepted `VSR_EVENT_RESTART` takes a
lease on the order even though it has no protocol effect. Keep the order
alive until RELEASE, as for any other accepted input graph.

An emitted operation pins its entire data graph until its matching COMPLETE is
accepted. Overwriting the caller's output array does not invalidate that graph.
Finish every access relying on the pin, including deferred zero-copy send
notifications, before completing. Storage may acquire its own references to
adapter-owned payload buffers; it must consume or copy core-owned descriptors
before completion. A completion carrying data is itself a new leased input;
its metadata must not retain pointers into the operation's core-owned records.
For example, a CAPTURE result copies the template's epoch/member descriptors
into adapter-owned storage instead of returning their arena pointers.

Every operation except RELEASE receives exactly one completion, including failed
submission and cancellation. A COMPLETE naming an unknown or already completed
operation ID returns `VSR_EINVAL`.
Cancellation means accesses have ended; it cannot undo an operation already
performed or certify successful persistence. A rejected completion still owns
its operation pin and transfers no new lease. Correct it or replace it with a
failure completion after external accesses end.

Limits count logical blob bytes, not encoded framing or host structure padding.
`command_bytes`, `result_bytes`, and `manifest_bytes` bound individual objects;
`message_bytes` bounds their aggregate in a message or log load. Typed array
counts separately bound metadata. `pinned_payload_bytes` counts payload bytes
once per occurrence in each admitted graph, including duplicate references;
sharing across leases counts again. Core-generated references to an existing
lease add no charge. Reserved completion capacity is unavailable to new input.
Adapters separately account for backing allocation sizes and external queues.
Admission also reserves the resources needed to make accepted input releasable:
an input queue cannot consume the final slots needed for its own LOAD, STORE,
APPLY, or result. Peer control traffic and bounded completions retain a path to
progress while proposal traffic is throttled. A permanently inadmissible graph
returns `ELIMIT`; temporary resource pressure returns `AGAIN` without consuming it.
