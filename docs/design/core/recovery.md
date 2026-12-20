# Quorum recovery and boot restore

Covers: nothing; [transition.md](transition.md) covers the module's files and links this doc.
Contract: `include/vsr.h`; docs/protocol.md "Restart and persistence", "Messages from before a crash", "Epoch handoff and witnesses"
Tests: `tests/integration/view_change_edges.c`, `tests/integration/full_log.c`, `tests/regression/recovery_into_handoff.c`, `tests/regression/epoch_announcement_recovery.c`, `tests/regression/review_epoch_recovery_vote.c`, `tests/regression/recovery_before_boundary.c`, `tests/regression/admitted_recovery.c`, `tests/regression/learner_settles.c`, `tests/regression/seeded_recovery.c`, `tests/regression/witness_recovery.c`, `tests/regression/promoted_witness.c`, `tests/regression/restart_without_refill.c`, `tests/regression/recovery_below_view.c`, `tests/regression/restart_seed.c`

## Purpose

This doc says how the transition module brings a restarted replica back:

- quorum recovery, after state loss or a replicated-mode restart of an
  installed member, which asks the other members for the group's history;
- the round in which a learner settles the recovery it owes, which asks the same of
  a group that doesn't name it;
- boot restore, which resumes the protocol state of an intact store when
  the replica does not need quorum recovery.

[transition.md](transition.md) holds the rest of the module: its numbered
invariants, its state and how it is driven, the other rounds, the stored and
wire forms, the edges, the failure handling and what the module's other tests
prove. The invariants named below are its.

## How it works

### Recovery

`begin_recovery` starts a round with a fresh nonce, sets
`VSR_STATE_RECOVERING`, and marks the hard state dirty. It keeps any
existing `recovery_owed`; if there is none, it sets `VSR_OWED_RESTART`.
It has no election timer.

The replica also keeps the highest view that a response has told it of. That
starts at zero, not at the replica's own view, and outlives the round until
the replica enters an epoch or learns a later restart number. An earlier
restart number never supplies a response for the round.

- **Requests.** `recovery_poll` sends RECOVERY to each other member, one
  per poll, and resends on the retry timer. A round that follows a failed
  selection waits first ([transfer.md](transfer.md) "Restarting selection").
- **Answering.** A ready NORMAL member (`vsr_protocol_ready`) records the
  request's nonce, a later request from the same peer replacing it, and
  answers in `recover_response_poll`, one reply per poll: the primary with
  a current offer and number `log_end - 1` (it waits while it can make no
  offer), others with no state and number `stable_end - 1`. A sender that the
  group doesn't name is a learner that settles. It is answered in the same way,
  after the members, from one slot (`learner_peer`), which a later learner's request
  takes over. A reply is sent
  once; a round reset drops replies not yet sent, and the requester's retry
  asks again. A RECOVERY from a peer that the group names full may also make a full
  member take a checkpoint, whatever state it is in (`vsr_checkpoint_ask`,
  [checkpoint.md](checkpoint.md) "Capture").
- **Responses.** A response counts if it echoes the nonce, is from a view no
  lower than the highest told and than `last_normal_view`, carries state exactly
  when it comes from that view's primary, and its offer is compatible and in that
  view. It may be from below the replica's own view, which the replica may have
  called alone
  ([decisions/recovery-takes-the-told-view](../decisions/recovery-takes-the-told-view.md)).
  A response that raises the highest view told restarts the recovery with a new
  nonce if others were already counted, so counted responses all share one view.
  It also does if it is from above the replica's own view, which the replica then
  adopts at once with its primary.
- **Selection.** With `q` responses from other members, the primary of the
  highest view told among them and its offer the best, the replica selects with
  goal `TARGET_RECOVERY` and `rebuild` set. If that view is below its own, it
  first takes that view and its primary and marks the hard state dirty. Until
  then it keeps the stored view, which may fence a vote. A replica that is itself
  the primary of the highest view told waits until its peers move to another view.
- **Witness.** When the offer has a checkpoint and the current group names
  the replica as a witness, it selects only once the numbers of `f + 1` full
  members' counted responses, the primary's among them, reach the
  checkpoint's op. Until then the round stays open, the retry timer asks
  every member again, and a later response replaces its sender's number.
- **Promoted witness.** A witness that the current group names as a full member, as
  after a restart in a handoff, counts the primary's response but doesn't consider an
  offer whose checkpoint doesn't reach its own log (`offer_reaches`,
  [transfer.md](transfer.md) "Discovery, catch-up and warming"). So the round stays
  open in the same way until the primary has taken a checkpoint that does
  ([decisions/promoted-witness-waits-for-checkpoint](../decisions/promoted-witness-waits-for-checkpoint.md)).

The quorum and checkpoint-prefix gates above are the ordinary recovery rules.
For a later number, the primary's complete, nonpartial offer can suffice:
`primary_enough` requires a number above the last normal view, no promise
above the offered view, and, for lost-store debt, a promise in that number.
Otherwise `q` same-view answers are still required. A foreign selection
skips the witness's `f + 1` prefix wait and the promoted witness's old-log
reach test; the [foreign base comparison](restart.md#joining-a-later-number)
then proves or replaces the old history.

On completion the replica clears `recovery_owed` to `VSR_OWED_NONE`. The
NORMAL record it stores for that already says that nothing is owed. If the epoch is
TRANSFERRING it hands the installation to the epoch module, as an epoch
transfer does; otherwise it becomes NORMAL and acknowledges.

Within one restart number, a recovery whose replay ends with an uncommitted
RECONFIGURE of the current epoch at the log's end (`proposed_boundary`) does not complete: the replica may
have voted in the epoch that entry starts (docs/protocol.md "Epoch handoff and
witnesses"). It stays RECOVERING, still owed the recovery, and restarts its
selection as after a failure, whether or not it is a member of the
next group. It leaves either through the epoch module, once it learns that the
boundary committed, or by completing a round whose history no longer holds the
entry. Joining a later number does not wait on an uncommitted RECONFIGURE:
the old history is not evidence that the replica voted in the next epoch of
the later number.

If the recovered history shows that boundary committed, the replay phase waits
without starting another round: it stores no NORMAL record and keeps
`recovery_owed`. When commit notification reaches the entry, the epoch
module enters the next epoch. Transition clears `VSR_OWED_RESTART` there;
`VSR_OWED_STORE` still requires quorum recovery if the new group names the
replica and tolerates a fault. A full member can't get past the phase before
commit notification anyway. A witness's replay waits for none, so this rule
holds it.

### Settling a learner's debt

A learner that owes a recovery can prove that no earlier run of it voted in a later
epoch than the one it follows
([decisions/learner-settles-its-debt](../decisions/learner-settles-its-debt.md)).
`warm_poll` starts the round (`ROUND_SETTLE`, `begin_settling`) in place of a warm-up
discovery when the learner is idle, `recovery_owed` is not `VSR_OWED_NONE`,
the epoch is STEADY and the replica is in neither of its groups. The round
differs from a recovery in this:

- **State.** The learner stays WARMING and the hard state isn't marked dirty, so a
  round that settles nothing stores nothing.
- **Turns.** The round has one heartbeat, from when it last drew its nonce. If it
  has selected nothing by then, `warm_poll` goes on with a discovery at a single
  member, and the next idle heartbeat starts another round. So a learner whose group
  can't answer still follows it.
- **Responses.** They are counted as in a recovery, but none from below the
  learner's own view counts: it has that view from a NORMAL member, so it was
  established. The primary's offer must reach the committed floor, as in a discovery.
- **Selection.** The offer becomes a warm-up target (`TARGET_WARM`) marked `settles`.
  A transfer that fails restarts as a plain warm-up.
- **The end.** When the replay ends, the learner holds the offer to its end. It waits
  until commit notification has reached the commitment. A committed RECONFIGURE takes
  it into the next epoch there, still owing. If `proposed_boundary` is set, the
  history ends in an undecided RECONFIGURE, and the debt stays. Otherwise the
  learner clears `recovery_owed` and marks the hard state dirty. A crash before
  that record is safe leaves it owing.

### Boot restore

`vsr_transition_boot_loaded` runs once a store is recovered:

1. A recovered checkpoint is handed to `vsr_checkpoint_recover`; refusal
   fails the replica. It starts an INSTALL on a full member unless the view
   is in a later restart number than the last normal view.
2. RETIRED stays RETIRED, with replay off, whatever its phase.
3. It takes `recovery_owed` from the record. Under replicated durability,
   it preserves `VSR_OWED_STORE`. Otherwise it sets `VSR_OWED_RESTART` only
   when the current membership names the replica and the stored phase is
   INSTALLED or STEADY, and clears the debt in all other cases. An intact
   store cannot forget the flushed installation required to vote in a
   later epoch (decisions/few-records-are-flushed).
4. A view in a later restart number than the last normal view resumes
   discovery, recovery or the TRANSFERRING epoch path without local replay
   of the staged base. Otherwise, a learner in a STEADY epoch starts a
   warm-up; a learner in an unfinished installation restores toward
   TRANSITIONING. Either keeps what step 3 set, until it settles.
   This comes before step 5 because a learner's WARMING state is recorded as
   a RECOVERING hard state (`vsr_protocol_hard`).
5. A current member with recovery debt starts quorum recovery in replicated
   mode. In durable mode a current member resumes a RECOVERING record, but
   can restore a faultless NORMAL record that still owes a lost-store debt
   in later epochs. A durable old-epoch fence resumes RECOVERING until the
   new epoch is learned; that epoch clears the restart debt.
6. Otherwise boot restore runs with replay on, toward the recorded state
   for a current member or TRANSITIONING for a removed donor.

`vsr_transition_boot_missing` runs when there is no store and marks the
identity and hard state for writing. A RECOVER start sets `VSR_OWED_STORE`;
a JOIN start has `VSR_OWED_NONE`. A seed epoch above zero instead
starts the hinted warm-up (see [transfer.md](transfer.md) "Discovery,
catch-up and warming"), writing nothing yet; a JOIN start or a replica
absent from its seed starts a warm-up; any other member starts quorum
recovery. The hinted warm-up of a RECOVER start turns into a quorum recovery once
it has discovered the epoch, if that names the replica, and the epoch module
installs what it brings ([epochs.md](epochs.md) "A member without a store").

`boot_restore_poll` first starts the snapshot install when no checkpoint
was recovered (`vsr_checkpoint_adopt` with none: genesis on a full member,
nothing on a witness). It waits for the checkpoint module, application and
results to be idle, the adoption to have succeeded, and a full member's
replay to be over (`replayed`). If the host has no room for another entry, it
then waits until a checkpoint of what is applied is published, or room is reported
(decisions/full-log-takes-a-checkpoint). It loads
the last log entry when an uncommitted suffix's tail is not cached, then
sets `warmed`, turns replay off and enters the recorded state: NORMAL,
VIEW_CHANGE in the recorded view, or TRANSITIONING.

A replay is over once the application and the stored client results reach
`applied_limit`. That is `stable_commit`, except for a replica that is not a
full member of the current group but is a witness there or was a full
member of the previous group: it applies only through the epoch boundary.
In an unfinished handoff a replay is over at the boundary already, and the rest
is applied after the restart ([transfer.md](transfer.md) "State transfer").

## Tests that prove it

Regressions of invariant 9. [transition.md](transition.md) "Tests that prove it"
has the module's other tests.

- `recovery_into_handoff`, `epoch_announcement_recovery` and
  `review_epoch_recovery_vote`: a recovery across epochs.
- `recovery_before_boundary`: no recovery completes under an undecided boundary,
  whether it then commits or is discarded, in a steady epoch or inside a handoff,
  across a durable restart, and for a member that the next group leaves out; nor
  does a witness's under a committed one that it hasn't been notified of; and a
  discarded boundary that the group has trimmed holds nobody back.
- `admitted_recovery`: a replica that a RECONFIGURE admitted and that lost its
  state recovers from a quorum in the first group that names it and has `f > 0`;
  the debt is stored, survives further restarts and epochs, and is cleared once
  paid; learners that owe nothing need one donor.
- `learner_settles` (invariant 8 too): a learner settles its debt with `q` answers
  from one view, the primary's among them, and a history without a RECONFIGURE, and
  with nothing less; it follows the group meanwhile, stores only the record that ends
  the debt, owes until that record survives a crash, and shares the members'
  one slot. Restarting an intact replicated-mode learner introduces no debt
  and preserves any lost-store debt already recorded.
- `seeded_recovery`: a member without a store whose seed names it.
- `witness_recovery`: a witness that lost its state waits for `f + 1` full members
  to hold the prefix, whatever role it restarts with, and no longer; a full member
  keeps a prefix that closes with the checkpoint's entry though its image is lost,
  and no other.
- `recovery_below_view`: a member that called a view alone and crashed recovers in
  its group's lower view, with three members and five; it keeps the stored view
  while fewer than `q` answer, across another crash too; an answer from below its
  last normal view doesn't count, and answers from two views don't add up.

## Known limits

- A recovering replica that is the primary of the highest view its peers
  report waits, with no timer of its own, until they move to another view.
- A witness that lost its state stays RECOVERING while fewer than `f + 1`
  full members can answer that they hold the checkpoint's prefix
  (decisions/witness-recovers-after-full-members).
- With `f = 0` a replica that lost its state cannot recover: `n`
  responses from `n - 1` peers never form ([model.md](../model.md)
  "Replication and recovery").
