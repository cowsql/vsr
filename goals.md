## fence-restart: Let a durable member with its disk rejoin at once

**Problem.** `open/epoch-fence-restart-owes-recovery`: under `VSR_DURABLE`, a member that lacks
the boundary of a new epoch stores a RECOVERING record, which ends its votes in the old epoch.
If it crashes before it stores anything for the new one, it starts a quorum recovery, though its
disk is intact and the record says that it owes none. With one more member down the group then
stops. The paper lets such a node rejoin as soon as it has read its disk (4.3).

**Change.** A durable restart from a RECOVERING record that owes nothing goes on with the handoff
it was in. It casts no vote in the old epoch, and it finds the new epoch again by asking the
members it knows. First a regression test that fails, then the fix, then the record goes.

**Does not change.** A record that owes a recovery still leads to one. So does every restart in
replicated mode. The fix shouldn't need a new stored or sent field, or a new flush; if it does,
ask before building it.

**Check.** `crash_in_transfer` in `tests/regression/donor_changes_view.c` without the part that
skips this window. The member never votes in the old epoch after the restart.
`recovery_before_boundary`, `epoch_announcement_recovery` and `review_epoch_recovery_vote` pass
unchanged. `make check` passes.

Pull request #306 closed the same record on a branch that won't land. It may be read for the
idea. It rests on flushes and restart rules that must not come back.

## plain-learners: Remove the round that settles a learner's debt
After: fence-restart

**Problem.** A learner that restarts without its state owes a quorum recovery, since it may have
voted in a group it no longer knows (`decisions/lost-learner-recovers-by-quorum`). That is the
paper's recovery and stays. `decisions/learner-settles-its-debt` adds a round of our own, in which
the learner asks a quorum of a group it isn't in to prove that it never voted. The paper has
nothing like it, and the case works without it.

**Change.** Remove the round: `ROUND_SETTLE`, the mark on its target, the slot in which a member
answers RECOVERY from a learner, its turns with the warm-up, its tests and its decision record.
A learner that owes a recovery keeps the debt until a group that tolerates a fault names it, and
recovers there by quorum. Record in `decisions/lost-learner-recovers-by-quorum` that the round was
tried and why it went.

What a host must know, in `docs/vsr-api.md` "Initialization" and `docs/protocol.md`:
- a learner that restarted without durable state, which in replicated mode is every restart, counts
  as one of the unavailable members of the group that admits it, at most `f` of them;
- a replica that never voted in any group can instead be started with JOIN and an empty store
  before the RECONFIGURE, and owes nothing.

**Does not change.** Warm-up, who may be admitted, the stored field `recovery_owed`, and the rule
that a learner behind its group counts as unavailable.

**Check.** `admitted_recovery` still shows that an admitted learner without its state recovers from
a quorum and only then votes. One scripted test in each durability mode: a group of three replaces
a dead member by a learner that lost its state while it warmed up, reaches STEADY and loses nothing.
The schedulers of `tests/fuzzy/` count such a learner when they choose a membership. RECOVERY from
a sender that the group doesn't name gets no answer. `make check` passes.

## permanent-loss: Report a group that lost too many members
After: plain-learners

**Problem.** In the paper a member counts as failed until it has recovered its state (8.2), and the
group survives at most `f` of those. Main departs from this twice:

1. With more than `f` members without their state, each waits in RECOVERING for ever, and the host
   isn't told.
2. With `f = 0` a member that lost its state installs an epoch from one donor and goes on. Members
   can then commit different entries: `open/faultless-primary-reuses-op`,
   `open/lost-state-installs-partial-log`.

**Change.**
- Remove the second case. A member that owes a recovery never installs an epoch that names it from
  one donor, also with `f = 0`; it stays RECOVERING. Both open records go. A replica that the epoch
  doesn't name still follows from one donor, as now.
- A new flag in `vsr_status.waiting` says that the group has lost too many members. A member sets it
  when, for `view_timeout_ns`, more than `f` members of its current group, itself included, have
  been recovering. It learns that from the RECOVERY messages it gets, in NORMAL, VIEW_CHANGE and
  RECOVERING alike. With `f = 0` its own loss is enough. Both durability modes are the same here.
- The flag only reports. The member goes on as it would without it, proposals included, and the flag
  goes if the group recovers after all. No new message, stored field or option.
- `docs/vsr-api.md` says what it means for an operator: the group looks lost. Late recovery requests
  can raise the flag in a healthy group, so the operator confirms the loss first: more than `f`
  members whose own status says that they are recovering at the same time. Then the group won't come
  back, and a new one has to be started. (Decided by the owner on card 950.)
- The owner's rule, in the text of this milestone, goes into `DESIGN.md`. `docs/design/model.md`
  gets a section with each deliberate addition to the paper and its reason: votes confirmed in
  rounds, quorum reads in place of leases, views called by a quorum, the witness rules, the storage
  limits. Leave out what isn't an addition.

**Does not change.** Recovery with at most `f` members without their state.

**Check.** Short scripted tests, in both modes:
- Three members, two without their state: every live member reports it, nobody serves a request, and
  nothing is committed. With one such member, it recovers and nobody ever reports.
- A rolling restart of all three, each after the one before has recovered: no report.
- Two members that are cut off but keep their state: no report.
- The schedules of the two open records end in the report, and no two members commit different
  entries at one position.
- A group of one that lost its state reports it.

`make check` passes.
