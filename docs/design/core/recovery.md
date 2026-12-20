# Quorum recovery and boot restore

Covers: nothing; [transition.md](transition.md) covers the module's files and links this doc.
Contract: `include/vsr.h`; docs/protocol.md "Restart and persistence", "Messages from before a crash", "Epoch handoff and witnesses"; docs/vsr-api.md "Application operations and failures"
Tests: `tests/integration/view_change_edges.c`, `tests/integration/full_log.c`, `tests/regression/recovery_into_handoff.c`, `tests/regression/epoch_announcement_recovery.c`, `tests/regression/review_epoch_recovery_vote.c`, `tests/regression/recovery_before_boundary.c`, `tests/regression/admitted_recovery.c`, `tests/regression/seeded_recovery.c`, `tests/regression/witness_recovery.c`, `tests/regression/promoted_witness.c`, `tests/regression/restart_without_refill.c`, `tests/regression/recovery_below_view.c`, `tests/regression/restart_seed.c`, `tests/regression/waiting_status.c`

## Purpose

This doc says how the transition module brings a restarted replica back:

- quorum recovery, after state loss or a replicated-mode restart, which asks
  the other members for the group's history;
- boot restore, which brings a durable restart back to the state its hard
  state records.

[transition.md](transition.md) holds the rest of the module: its numbered
invariants, its state and how it is driven, the other rounds, the stored and
wire forms, the edges, the failure handling and what the module's other tests
prove. The invariants named below are its.

## How it works

### Recovery

`begin_recovery` starts a round with a fresh nonce, sets
`VSR_STATE_RECOVERING`, sets `quorum_recovery`, and marks the hard state dirty.
It has no election timer.

The replica also keeps the highest view that a response has told it of. That
starts at zero, not at the replica's own view, and outlives the round: only
entering an epoch clears it.

- **Requests.** `recovery_poll` sends RECOVERY to each other member, one
  per poll, and resends on the retry timer. A round that follows a failed
  selection waits first ([transfer.md](transfer.md) "Restarting selection").
- **Answering.** A ready NORMAL member (`vsr_protocol_ready`) records the
  request's nonce, a later request from the same peer replacing it, and
  answers in `recover_response_poll`, one reply per poll: the primary with
  a current offer and number `log_end - 1` (it waits while it can make no
  offer), others with no state and number `stable_end - 1`. Requests in the
  current epoch from outside the current group get no answer. A reply is sent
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

On completion the replica clears `quorum_recovery`, and the NORMAL record it
stores for that already says that nothing is owed. If the epoch is
TRANSFERRING it hands the installation to the epoch module, as an epoch
transfer does; otherwise it becomes NORMAL and acknowledges. A later descriptor
can interrupt before that NORMAL record takes effect. The RECOVERING fence that
follows it carries the cleared debt from the issued record, even if the replica
never entered NORMAL (see `restart_without_refill`).

A recovery whose replay ends with an uncommitted RECONFIGURE of the current
epoch at the log's end (`proposed_boundary`) does not complete: the replica may
have voted in the epoch that entry starts (docs/protocol.md "Epoch handoff and
witnesses"). It stays RECOVERING, still owed the recovery, and restarts its
selection as after a failure, whether or not it is a member of the
next group. It leaves either through the epoch module, once it learns that the
boundary committed, or by completing a round whose history no longer holds the
entry.

If the recovered history shows that boundary committed, the replay phase waits
without starting another round: it stores no NORMAL record and keeps
`quorum_recovery`. Commit notification reaches the entry, the epoch module enters
the next epoch, and the recovery starts again there. A full member can't get past
the phase before that notification anyway. A witness's replay waits for none, so the
rule is what holds it.

### Suspected group loss

`VSR_WAITING_RECOVERIES` is a local warning, never an input to quorum,
recovery, or service decisions. A current member counts itself only while
running a quorum recovery it still owes. Durable epoch fences, learners,
and membership known only through a later seed are not quorum recoveries.
It counts each other current member once, from accepted RECOVERY requests
for its cluster and epoch, regardless of view and without requiring that
it can answer the request.

A request is evidence for `2 * retry_ns` of the receiving member after
receipt on its clock, leaving one retry interval of slack even when
`retry_ns > view_timeout_ns`.
Requests before the first TIME count from that TIME. A retry or duplicate
refreshes its sender's observation. Silence is not evidence of loss, and
other messages don't cancel an observation. Old requests may overlap after a
peer has finished recovery, so even a healthy group can report.

`vsr_transition_waiting_recoveries` expires observations before counting.
Above `f` continuously for `view_timeout_ns` sets the bit; refresh does not
move the onset while the count stays above `f`. A TIME at or beyond an
expiration that breaks the threshold ends that interval before another
message can refresh it. The next expiration while above `f` and the pending onset are
deadlines, including when traffic stops; dates beyond the clock are not
armed. A change of epoch or process restart forgets this evidence, but an
ordinary round reset does not. The bit is off before TIME and in terminal
states. See the API contract for how to confirm actual group loss.

### Learners

A learner can owe a quorum recovery but cannot run one while the current group
leaves it out. It follows the group by ordinary warm-up without clearing the
stored debt. When it learns an epoch that names it, it must recover there
by quorum before voting, even where `f = 0` prevents recovery
(decisions/lost-learner-recovers-by-quorum).

### Boot restore

`vsr_transition_boot_loaded` runs once a store is recovered:

1. A recovered checkpoint is handed to `vsr_checkpoint_recover`, which
   starts its install on a full member; refusal fails the replica.
2. RETIRED stays RETIRED, with replay off, whatever its phase.
3. `quorum_recovery` is set under replicated durability, or when the record
   says that a recovery is owed.
4. A learner in a STEADY epoch starts a warm-up; a learner in an unfinished
   installation restores toward TRANSITIONING. Neither clears the debt.
   This comes before step 5 because a learner's WARMING state is recorded as
   a RECOVERING hard state (`vsr_protocol_hard`).
5. A current member that owes recovery starts quorum recovery, whatever its
   recorded state. A partial installation or a NORMAL record with debt cannot
   restore participation.
6. Any remaining RECOVERING record is a fence of an epoch the replica has
   left. It stays RECOVERING (`fenced_restart`), without a
   recovery round or an election timer. It drops messages of the fenced epoch
   and asks known peers for a later descriptor ([transfer.md](transfer.md)
   "Questions for a later descriptor"). The stored fence already ends its vote:
   it needs no further flush to prove that fact when it learns the descriptor again.
7. Otherwise boot restore runs toward the recorded state, with replay on.

`vsr_transition_boot_missing` runs when there is no store and marks the
identity and hard state for writing. A RECOVER start sets `quorum_recovery`,
a JOIN start doesn't. A seed epoch above zero instead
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
  state must recover from a quorum in the group that names it. The debt is
  stored, survives further restarts and epochs, and is cleared once paid. A
  named member in an epoch with `f = 0` stays RECOVERING even if an old record
  says TRANSITIONING with a prefix past the boundary, or says NORMAL with debt.
  Learners that owe nothing need one donor. In both durability modes a
  learner that loses its state while warming can replace a dead member but
  cannot vote with fewer than `q` answers, even after catching up to the old
  group. The new group reaches STEADY and retains its acknowledged writes.
  The two `f = 0` safety histories also require the warning in epoch 1.
- `waiting_status`: a singleton and two concurrent state losses report;
  one loss, rolling recovery with prompt delivery, and partition silence
  do not. Real late requests can warn while a new write commits. The
  scripts also check deduplication, view and epoch changes, expiry and
  deadlines, and distinguish boot into a quorum recovery from discovery
  and an intact durable fence.
- `view_change_edges` (invariant 8): primary and backup ignore a RECOVERY from
  outside their group, and still answer a member's RECOVERY.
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
