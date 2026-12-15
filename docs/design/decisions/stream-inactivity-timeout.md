# A stream without progress for handshake_timeout_ns ends with RETRY on both sides

Governs: `src/io/stream.c`, `src/io/stream.h`, `include/vsr-io.h`, `src/io/store.c`
Formerly: 56

A stream's inactivity timeout is `handshake_timeout_ns`; there is no option
of its own. A stream that makes no progress for that long ends with `RETRY`
on both sides.

Not every frame, completion or caller call is progress:
decisions/stream-early-ends lists what re-arms the timer and when it is
disarmed. A requester that has the END and only waits for its caller's DATA
completions is untimed. A source lingering after its END for the
requester's close is closed by this timer (decisions/stream-early-ends,
decisions/stream-close-order). A timer armed while the engine processes
completions counts from the next poll's time
(decisions/engine-kernel-for-links).

The store's `versions` table stays sized like the op ring.

Why: It settles the timeout without a new knob before real transfers are
measured. A smaller `versions` bound would rest on the core's uncommitted
suffix, which needs the core to state that bound.

Rejected: A dedicated timeout option now: nothing measured yet says how to
set it. A smaller `versions` bound: it needs a core-side statement of the
bound, which the core does not make.
