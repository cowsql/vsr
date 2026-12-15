# A REQUEST the core refuses at the step gets no REPLY

Kind: gap
Affects: `src/io/loop.c`

The step loop drops an event that `vsr_step_many` refuses, a negative
status at that event (`drop_invalid`). The event's lease goes back to the
caller through a RELEASE op, and no REPLY is sent. Two kinds of REQUEST
reach that path:

- REQUESTs queued before a STOP: the stopping core refuses them, and the
  client times out (decisions/replica-life-cycle).
- REQUESTs the core's validation refuses, with `EINVAL` or `ELIMIT`. One
  example is a RECONFIGURE naming more members than `VSR_MAX_MEMBERS`.
  `vsr_io_submit` checks only the data and a nonzero client id, so such a
  REQUEST is queued and reaches the core (decisions/step-loop).

The caller can tell such a request from one still in flight only by that
RELEASE. The dropped REQUEST also keeps the client-table place its
admission took (open/engine-refused-request-holds-admission).

Both cases share the one drop path. An engine-made REPLY for a dropped
REQUEST would close both: `INVALID` for a validation refusal, and a status
that sends the client elsewhere for a stopping replica.
