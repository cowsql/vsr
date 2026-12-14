# A transfer reports its round's past deadlines

Kind: bug
Affects: `src/transition.c`

How it shows: while a state transfer runs, `vsr_transition_deadline`
reports a deadline at or before the TIME the replica has just consumed,
from about `retry_ns` after the selection until the transfer ends. A host
that wakes at the deadline polls in a loop for the rest of the transfer:
while a fetch waits on its source, a snapshot adoption or a load runs, or
replay catches up. A transfer longer than `retry_ns` is the common case.

To reproduce it, take the scenario of
`interrupted_transfer_preserves_suffix` in
`tests/integration/transitions.c` (`retry_ns = 5`, `view_timeout_ns = 50`)
and feed both survivors TIME 56 to 99 with the log LOAD held. The primary
of view 1, whose target is its own offer, reports deadline 60 at every
TIME from 60 on, in VIEW_CHANGE.

Why it happens: `vsr_transition_deadline` reports the round's `retry_at`
whenever a round is open, and its `election_at` whenever a target is
active. Once a target is active, `view_poll`, `recovery_poll` and
`discovery_poll` return before they look at `retry_at`, so it stays where
the round's last request left it. The transfer's own fetches use the
target's timer (`target.retry_at`). A warm-up target also keeps the
`election_at` that `begin_discovery` armed, but `vsr_transition_poll` acts
on that timer only in a catch-up round or for a primary or backup target.
So a warm-up longer than `view_timeout_ns` reports that time too, after it
has passed.

What would close it: report the round's `retry_at` only while no target
is active, and `election_at` only for the rounds and goals that act on it.
Add a regression test that holds a transfer past `retry_ns` and fails when
a TIME is consumed with a deadline at or before it.
