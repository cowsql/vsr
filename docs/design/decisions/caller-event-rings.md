# Caller events queue per replica in a priority ring for COMPLETE and STOP and an `events` ring for the rest

Governs: `src/io/loop.c`, `src/io/replica.c`, `src/io/snapshot.c`, `include/vsr-io.h`
Formerly: 128

COMPLETE and STOP queue in a priority ring of `operations + 1` entries.
Every other CORE event queues in the `events` ring. The caller follows the
same priority when offering events it kept: CORE COMPLETE and STOP before
the rest, in arrival order within each group. Each call still takes a prefix
of the array offered; the caller owns the suffix and its leases.

`vsr_io_submit` refuses in this order:

1. `EINVAL` for a replica not attached or STOPPED, an engine lease id,
   data without a lease or a lease without data, TIME, MESSAGE, ROOM and
   CLIENT_ROOM, a REQUEST without data or with a zero client id, and after a STOP every
   REQUEST, CLIENT_QUERY, READ and CHECKPOINT.
2. `AGAIN` for a full ring.

It never asks whether the store takes a REQUEST's client: the core does
(decisions/core-admits-clients).

A COMPLETE of an op the snapshot module forwarded is consumed by the
module during the call, and its lease is returned at once as a RELEASE op;
the call returns `AGAIN` while the forwarded ring has no room for it, and
`EINVAL` when the module refuses the completion.

Why: The core accepts a COMPLETE only for an op it emitted, so the
priority ring's bound is the core's own: a caller within the core's
contract never finds it full, and a completion the engine has taken is never
stuck behind requests. The caller must give completions priority too:
when a request waits for the last route and freeing it needs a completion,
polling alone cannot make room for that request.
Queuing completions behind a caller's burst of requests would
stall the core's pipeline while its budget is spent on the burst.
The module copies the
caller's checkpoint during the call, so holding the lease further would
only delay the caller.

Rejected:

- One ring for all events: completions stuck behind requests.
- Skipping a refused event in `vsr_io_submit`: a prefix count would no longer
  tell the caller which events and leases it still owns.
- The caller releasing its own lease after a snapshot COMPLETE: an
  asymmetric rule for one op.
