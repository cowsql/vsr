# late-votes: a restarted learner that may have voted (waits for an answer)

The question went out as message 1131 of the goal's designer, to task 432 (it
was passed on to task 422). Nothing here is built, and the repository's design
doesn't say it yet. Cut it only with the answer.

## The loss

Epoch 0 is {1, 2, 3}, f = 1. Replica 4 starts with JOIN and is admitted: epoch 1
is {1, 2, 4}, f = 1. Member 1 leads view 0 of epoch 1.

1. Member 1 commits a write W with member 4. Member 2 is NORMAL in epoch 1 and
   misses W.
2. Member 4 loses its state and restarts with RECOVER and its seed, epoch 0,
   which doesn't name it. It warms up as a learner.
3. Nothing from member 1 reaches it. Member 2 tells it of epoch 1. It installs
   member 2's history and is NORMAL in epoch 1 without W.
4. Member 1 is cut off. Members 2 and 4 elect view 1 without W.

Code: `vsr_transition_boot_missing` and the learner part of
`vsr_transition_boot_loaded` start a warm-up and leave `quorum_recovery` unset,
so `vsr_transition_epoch_recover` returns false.

## If the answer is the recommended choice

Require the quorum, unless the durable store survived or the replica starts with
JOIN.

- With no store and RECOVER, a replica absent from its seed warms up as now and
  owes a quorum recovery, as one with a later-epoch seed already does.
- With a store under `VSR_REPLICATED`, a learner warms up as now and owes one.
- With its store under `VSR_DURABLE`, or started with JOIN, it owes none.
- It pays in the first epoch that names it, when that epoch has f > 0. As a
  learner it keeps following epochs, still owing.
- Nothing new is stored. So a durable learner that lost its store, stored a new
  learner's record and restarted again before it learned the epoch that names it
  has forgotten that it owes. That window becomes an open record,
  `open/learner-forgets-owed-recovery`, kind bug. Closing it needs a hard state
  that tells the two kinds of learner apart, and a new store format.

Design to deliver before cutting the change:

- `docs/protocol.md` "Epoch handoff and witnesses": the single-donor transfer is
  for "a learner that never voted", and say which that is. The paragraph on what
  a reconfiguration may propose counts such a learner among the members without
  recoverable state.
- `docs/vsr-api.md`, under the start table: what RECOVER means for a replica
  absent from its seed, and that JOIN with an empty store states that no
  RECONFIGURE has named the replica.
- `docs/design/core/transition.md` invariant 9 and "Boot restore";
  `docs/design/core/epochs.md` invariant 11.
- `docs/design/decisions/lost-learner-recovers-by-quorum.md`. Rejected: the two
  other choices of the question, and making each learner that ever restarted owe
  a recovery, which would stop a group from being replaced by durable learners
  that were only restarted.

The change, `after` 481, titled "Recover an admitted member". Acceptance:

1. The schedule above, in a new regression test, in both modes: fails on the old
   core. With the fix, member 4 isn't NORMAL while member 1 is away, and W is on
   all three once it is back.
2. The same with a VSR_REPLICATED store that survives. The in-memory store keeps
   only what was synced, so this may need a test over `tests/lib/io_world`.
3. A durable learner restarted with its store, and one started with JOIN, are
   installed from one donor as today, also when the whole next group is made of
   them.
4. `tests/regression/learner_restart.c` passes unchanged.
5. 200 seeds of the scheduler with the membership flag (`32`) and the late-vote
   flag (`128`).

## If the answer is "only when no store is left"

As above without the second bullet and acceptance 2. The open record also names
the power cut under `VSR_REPLICATED`: what wasn't flushed is lost, and the store
may be older than the admission.

## If the answer is "leave it"

Write `docs/design/open/learner-forgets-vote.md`, kind bug, affects
`src/transition.c`, with the loss above. The paragraph on EPOCH_STARTED in
`docs/protocol.md` "Messages from before a crash" then needs that exception.
No test goes into `XFAIL_TESTS` unless a change writes it.
