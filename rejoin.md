# late-votes: a restarted learner that may have voted

The owner decided (task 482, passed on by task 432 as the answer to message
1131): a replica always recovers from a quorum, unless its durable store
survived or it starts with JOIN as a node that never voted.

- **Design:** `docs/protocol.md` "Restart and persistence" and "Epoch handoff and
  witnesses"; `docs/vsr-api.md` "Initialization"; `docs/design/core/transition.md`
  invariant 9 and "Boot restore"; `docs/design/core/epochs.md` invariant 11;
  `docs/design/decisions/lost-learner-recovers-by-quorum.md`;
  `docs/design/open/learner-cannot-prove-it-never-voted.md`.
- **Shapes and schedules:** `contracts.md`, "The hard state records an owed
  recovery" and "A replica admitted by RECONFIGURE that lost its state".

## What the owner asked for

1. The test first. If no schedule reaches the loss, tell task 432 before the fix
   is built.
2. The debt counts once a learned epoch names the replica. Until then it warms up
   without voting, and `tests/regression/learner_restart` keeps passing. The
   f = 0 case in `vsr_transition_epoch_recover` stays as it is.
3. A second restart doesn't erase the debt. If that changes the log format, raise
   `VSR_IO_STORE_FORMAT`, with no compatibility code.
4. The documents say what a RECONFIGURE that names more than f such replicas does,
   how to avoid it, and never to use JOIN for a replica that may have voted.
5. No other exception. The cheap proof that a learner never voted is an open
   record and isn't built here.

## Why a field and not a state

Considered: a hard state WARMING for a learner that owes nothing, with RECOVERING
always meaning a debt. It needs no new field, but a learner that owes and is
installing an epoch that doesn't name it records TRANSITIONING, and a member of a
group with f = 0 records NORMAL. Both would forget at the next restart.
