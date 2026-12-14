# A replica can reach STOPPED with caller events queued, and detach drops their leases

Kind: bug
Affects: `src/io/loop.c`, `src/io/replica.c`

Found by reading the code; no test reproduces it yet.

After a STOP, the core refuses every REQUEST, CLIENT_QUERY, READ and
CHECKPOINT with `EINVAL`, unconsumed (`include/vsr.h`). The step loop in
`replica_step` drops one refused event per `vsr_step_many` call
(`drop_invalid`), and returns its lease through a RELEASE op. It takes at
most 256 steps per poll (`LOOP_STEPS_MAX`). Then `poll_replica` emits the
pending STATUS. If the core reached STOPPED in this poll, that STATUS makes
the replica STOPPED. A STOPPED replica is never stepped again.

So if more caller events were queued behind the STOP than the poll's steps
left, the rest stay in the `events` ring. That takes `limits.events` of
about 256 or more. Nothing returns their leases: `vsr_io_detach` checks
neither ring, and it empties the priority and `events` rings without a
RELEASE op. The caller never gets those leases back.

It would close if the engine marked the replica STOPPED only once its
caller rings were empty. Another way is for detach, or the poll of a
STOPPED replica, to return each queued caller event's lease as a RELEASE
op. A test would queue more than 256 REQUESTs before a STOP, poll until
STOPPED, and count the RELEASE ops.
