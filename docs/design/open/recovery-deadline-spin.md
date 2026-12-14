# A recovering replica reports a past deadline while its store is held

Kind: bug
Affects: `src/transition.c`
Test: `tests/regression/held_store_deadline`

A replica RECOVERING from a lost store (its RECOVERY LOAD answered
NOT_FOUND) reports a deadline at or before the TIME it has just consumed
for as long as its hard-state STORE is outstanding. A host that wakes at
the deadline polls it in a loop. The I/O layer's store holds that STORE
while it creates the log, and a RECOVER that finds no store creates one, so
the engine spins for the whole creation.

The recovery round sets its `retry_at` when the round begins, and
`recovery_poll` in `src/transition.c` returns early until the hard state is
stored (`hard_safe`). Nothing moves `retry_at`, and
`vsr_transition_deadline` still reports it.

The test starts one replica in RECOVER mode, answers its RECOVERY LOAD
NOT_FOUND, holds every other effect, and fails when a TIME event is
consumed with a deadline at or before that time.

It is closed when the deadline stays after the consumed TIME while the round
waits for its hard state; the test then passes and leaves `XFAIL_TESTS`.
