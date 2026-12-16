# A timer is reported only while something would act on it

Governs: `src/transition.c`, `src/core.c`, `src/internal.h`, `src/protocol.c`, `src/checkpoint.c`, `src/epochs.c`, `tests/lib/memory_cluster.c`

Each module's deadline counts a timer exactly while the module's poll or
event handler would act on it if it expired now. The condition a timer
counts under is the condition its action checks: the hard state stored, no
target selected, a request out. Where the action issues an operation, the
condition includes that `vsr_operation_acquire` would accept it, a question
the runtime answers without taking a slot. A timer that expires while its
condition does not hold stays expired, is not reported, and is acted on in
the step whose event makes the condition hold.

So a step that returns without `MORE` or an event error reports a deadline
later than the last TIME, or none, and a TIME before that deadline finds
nothing to do. The in-memory host checks both on every step (oracle H11 in
[harnesses.md](../harnesses.md)). The heartbeat and the peers' retries
count in every state: each TIME past them re-arms them, and the heartbeat
keeps `now` no older than `heartbeat_ns` for the timers a message arms.

Why: the host sleeps until the reported deadline. A deadline that has
passed and that no poll acts on keeps it awake for as long as the thing the
replica waits for takes, a STORE that creates the log or a long transfer,
at the cost of a full core. A deadline that is acted on but not reported is
the opposite fault: the action comes late, at whatever wakes the host next.

Rejected:

- Hiding past timers when a step ends idle. One rule in the runtime would
  cover every module, but it would also hide the timer that a module forgot
  to act on, and the host would sleep through it.
- Moving a timer on by `retry_ns` when its action is refused. The host
  would still wake for nothing, and the action would come up to `retry_ns`
  after the event that made room for it.
- Reporting the heartbeat only on a primary. A backup with no other timer
  would let `now` grow old, and a heartbeat would renew its election timer
  from that old time, so the timer could expire under a healthy primary.
