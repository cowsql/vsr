# The only durable holder of a new epoch's boundary can be a witness

Kind: bug
Affects: `src/protocol.c`, `src/epochs.c`, `src/transition.c`

In replicated mode, a full primary can send the final old-epoch COMMIT before
its disk has flushed the new epoch. An old witness can then commit the boundary
and flush the new epoch while both old full members' disks still lack it. If the
group loses power at that cut during a disjoint handoff, the witness announces
the new epoch after reboot, but no eligible full donor has the boundary. All
disks are intact and no new member has installed the epoch, yet the transfer
cannot finish.

Reproduction: `tests/regression/full_group_outage 'witness first'`. A durable
full donor must exist before a witness learns enough to be the first to preserve
the new epoch, or the epoch installation must be able to rebuild a full replica
from the witness and another source of its checkpoint image.
