# The seeded I/O scheduler can't find a primary that waits for a dead member

Kind: gap
Affects: `tests/fuzzy/iocluster.c`, `tests/regression/dead_backup_apply.c`

A primary that applies nothing until every member was sent the commitment
(decisions/boundary-final-commit), put back as a wait for every member at
every commit, fails no seed of `tests/fuzzy/iocluster`: none from 1 to 200
of profile 0, 200 actions, nor with I7 asking eight times as many requests
([iocluster.md](../iocluster.md), "What it finds"). The other three bugs put
back each fail a seed.

It hides because the simulated network gives up on a dead peer. A SEND to a
crashed member ends with RETRY within `connect_timeout_ns` or
`stall_reset_ns` (`vsr-sim.h`), the primary's next COMMIT to that member
counts as sent, and it goes on. I7 sees only delay. Only
`tests/regression/dead_backup_apply`, whose SENDs to the dead member never
end, catches the bug.

What would close it: a network fault, drawn under flag `128`, in which a
SEND to a crashed or partitioned member stays outstanding until the member
comes back or the link is reset by the engine itself, as a peer that drops
packets without a reset does; and a seed of iocluster that then fails I7
with the wait put back.
