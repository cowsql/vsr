# A blocked input frees a cache pin only once the protocol poll is idle

Governs: `src/core.c`, `src/internal.h`, `src/protocol.c`

When admission refuses an input with data for lack of room (too few free
lease slots beyond the reserved ones, or too few bytes beside the pinned
payload, the completion reservations and the progress reserve),
`admit_event` returns `VSR_AGAIN` and sets `relief_pending`. It does not
release anything then. The step loop goes on emitting output and polling
the protocol, and offers no input again in that call. Only when
`vsr_protocol_poll` reports that it made no transition, and the request is
still pending, does the loop clear the request and call
`vsr_protocol_relieve_pressure`. That call drops the log cache's reference
on one readable entry: one whose STORE has completed, so the store can
serve it again. The request lives in the instance, so a call that ends
before an idle poll leaves it for the next call. An admitted input clears
it. If the cache held the lease's last reference, its RELEASE is queued.
Output is emitted before any input is admitted, so that RELEASE goes out,
and its bytes are freed, before the refused input is offered again.

Why: the pin released could be the entry the next poll needs: the head of
the commit-notification loop, the head of an application batch, or the entry
a lagging peer is about to be sent. Released at admission time, it was
reloaded by the very next poll before the host retried the input, the retry
evicted it again, and the node never idled. The seeded scheduler found this
at the documented minimum payload budget (`tests/fuzzy/cluster 137 1 2000
quiet 3`); `tests/regression/pressure_reload.c` reproduces it. When the
poll is idle, no poll can consume the pin before the retry.

Rejected: releasing a readable cache pin at admission time, in the refused
input's own step. It livelocks as described above.
