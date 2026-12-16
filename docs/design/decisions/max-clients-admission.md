# `max_clients` is a deployment-wide limit that `vsr_io_submit` enforces with ELIMIT; the fence stays as an invariant

Governs: `src/io/loop.c`, `src/io/store.h`, `src/io/store.c`, `include/vsr-io.h`
Formerly: 27

`max_clients` limits the clients of the whole deployment. The primary
enforces it where requests enter: `vsr_io_submit` returns `ELIMIT` for a
REQUEST the store does not admit, so no replica's client table grows past
the limit. The core's fence when a client table fills stays, as an
invariant that admission keeps from firing, except in the cases
open/engine-busy-reply-ends-admission and
open/store-admission-crowds-out-logged-clients describe.

Admission counts every client in the table, in-flight incarnations
included. An incarnation is in flight from its admission until it is
indexed or replied to; the store keeps that as a flag in the client table
entry (decisions/admission-in-flight-flag). Indexing the request ends
it, and so does a REPLY whose status is not OK, BUSY included
(decisions/routing-details), or the drop of a refused REQUEST that holds
the place.

Admission is a side effect, so `vsr_io_submit` checks it last, after its
`EINVAL` refusals and after the room in the event ring
(decisions/caller-event-rings): a REQUEST the ring refuses never takes a
client-table place. When the engine drops one the core refused at its
step, the place its submit took goes to the client's next queued REQUEST,
or is given back when there is none. A place an earlier REQUEST took stays
(decisions/admission-in-flight-flag).

Why: Fencing a replica when a table fills is a time bomb under connection
churn. Admission at the primary keeps the clients the group completes within
the limit, on every replica. `vsr_io_submit` admits on a backup too, and a
place taken there counts against that backup's own table until the REPLY
gives it back.

Rejected:

- The fence as the only handling: a table filled by churn fences the
  replica.
- Admission control inside the core: admission at the primary's submit
  already keeps what the group completes within the limit.
