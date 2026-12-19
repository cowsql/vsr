# With f = 0 a primary that lost its state can propose another entry for an op

Kind: bug
Affects: `src/transition.c`, `src/epochs.c`, `docs/protocol.md`

How it shows: two members commit different entries at one op, and the client of
the second entry is told OK. Or a member finds another entry in its log than the
PREPARE brings, and latches `VSR_FAILURE_INVARIANT`.

Why it happens: a replica that owes a quorum recovery and learns an epoch with
`f = 0` installs it from one donor (`vsr_transition_epoch_recover`,
docs/protocol.md "Epoch handoff and witnesses"). A NORMAL member took part in
every decision of that epoch, so its history holds whatever was committed. It may
lack a proposal that wasn't decided. In a scripted run epoch 1 is members 1, 2
and 3:

1. Member 1, the primary of view 0, sends X at op 4. Member 3 stores it and
   member 2 doesn't hear of it.
2. Member 1 loses its store and restarts with RECOVER and a seed of epoch 0. It
   learns epoch 1, installs it from member 2, and is the primary of view 0 again.
3. It proposes Y at op 4. Member 3 doesn't get that PREPARE, but the COMMIT of
   op 4, and commits X.

Losing a store is past what a group with `f = 0` tolerates, and the contract names
this danger. Still, the replica goes on as if it had recovered, and nothing tells
the host. A member whose seed names such an epoch doesn't take the transfer: it
stays RECOVERING (`receive_discovery`).

What would close it: such a replica never leads the view that it took from the
donor, which needs a view that the others enter without its vote, or it takes the
longest log of all `n - 1` others, or it stays RECOVERING here too and the
contract says so.
