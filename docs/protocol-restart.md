# Restart of a whole group

This document is part of the [protocol contract](protocol.md). It says how a group
goes on after more members than its `f` lost what ordinary recovery needs, what may be
gone then, and how that is reported. [The adapter reference](vsr-api.md) says how a host
uses it. `n`, `f` and `q = n - f` are those of the protocol contract.

Restart-aware traffic screening, joining a later number and the read-barrier checks
are active, as are the handoff flushes and recovery rules in “An outage in the middle
of a membership change”. The core can join an already installed later history but
cannot allocate its number. It accepts restart orders and messages without running
the survey or round.

## What it is for

A recovering member needs answers from `q` other members that are NORMAL. Once more than
`f` members recover at the same time there are fewer than `q` others left, and no
recovery of that group ever ends. Under `VSR_REPLICATED` every installed
voting member in a steady group owes recovery after a restart, so one power
cut does this even with every disk intact. Under `VSR_DURABLE` it takes the
loss of more than `f` disks in a steady group.

Such a group goes on from the best history that its disks kept. This gives up
durability, never agreement: all members end with one history, the surviving history of
one of them. Operations that were answered shortly before the outage may be gone, and
every member, every reply and the client library say so.

What is kept for certain:

- every committed operation through the survived position, which is reported;
- every committed operation that a member which never went down had acknowledged before the
  outage, in the view in which it was committed or a later one, if that member's answer is
  part of the round. "Why a survivor's acknowledgment is enough" shows it, and names the
  two kinds of history for which it doesn't hold.

Not more than that:

- **A write that was answered by members that all lost power before it reached their disks
  is gone.** An operation is committed once `q` members hold it, so up to `f` members that
  stay up may lack it. Then no copy is left. `VSR_REPLICATED` does not require
  a flush for ordinary request replies, and that is its price. The restart number and the survived position in
  the status report the loss.
- **What only a member that an operator named as gone had acknowledged may be lost,** also
  if that member never went down. Its answer isn't part of the round.
- **A write that a member had confirmed only to an earlier primary than the one that
  committed and answered it can be lost,** also if that member never went down. It takes two
  changes of primary while the member is cut off, then a loss of power on the others. The
  group still reports that it restarted. This needs five members or more: with three or
  four, no primary can be elected without a member that holds such a write.

The planned round does not replace ordinary recovery: it does not start when
at most `f` members are down or stuck.

## The restart number

Every group has a restart number, 0 at first. It grows each time the group restarts from
what its disks kept. It is the high part of the view number:

```text
view = restart number × 2^40 + count within it
```

So it orders before the view wherever views are compared, and everything that carries a
view carries it: each message, hard state, entry, checkpoint, offer, fence and reply.
`VSR_VIEW_RESTART(view)` in `include/vsr.h` gives it. The primary of a view is the full
member at `view % full_count`, as always. On entry to a new epoch the replica takes the
greater of its current restart number and the one in the view accompanying the epoch
descriptor. Its view count starts at zero. Its last normal view also starts at count zero,
but keeps its own restart number: learning an epoch does not install a history.
A group uses at most 2^40 views in one restart number and 2^24 restart
numbers; a member that would pass either latches `VSR_FAILURE_EXHAUSTED`.

An entry is named by epoch, view and op. No restart number is ever given to two
histories, so this name stays unique: two logs that hold the same entry hold the same
entries before it, whatever was lost in between. The limits are under "What this does
not cover".

Screen messages against the highest restart number the receiver knows before counting
epoch or view evidence. Earlier-number traffic is dropped except for recovery and fetch
requests and START_EPOCH from an older epoch. These requests still obey the epoch, sender
and readiness checks. An eligible older-epoch request can receive NEW_EPOCH; an eligible
same-epoch request can learn the later number from the response. A retained revision of an
earlier number is not served as if it were of the later one. A higher number in an earlier
epoch does not make the receiver go back to that epoch. CHECKPOINT and EPOCH_STARTED
promises are scoped to a restart number, not to the view count within it.

## When a group restarts

A member is *stuck* while it is RECOVERING and lacks the answers it needs. One that has
them will finish. All of this must hold:

1. Every member of the group has answered, except those that an operator named as gone
   for good. At least `q` take part.
2. The stuck members and the gone ones that didn't answer are more than `f`.
3. At most `f` members lost their store, or an operator's order says to go on.
4. The group is `VSR_REPLICATED`, or an operator's order says to go on.

A member whose store was missing or set aside at its start, and that hasn't recovered
since, has lost its store. It says so and offers no history.

With 1 and 2 true, the old number is dead: see "Why the old number is over". Two parts
of a divided group can't both have `q` members, so an order to one member is enough and
can't start two groups.

An **operator's order** (`VSR_EVENT_RESTART`) names members that are gone for good, and
may carry `VSR_RESTART_LOSSY`: go on although the members that are left may lack writes
that only lost disks held. A durable group never restarts without that flag. A group in
which every store is missing restarts with it too, in epoch 0, with an empty history. An
order is kept in memory until the member that got it is NORMAL in a later restart number,
stops, or gets another one. A member that waits for an order reports
`VSR_WAITING_OPERATOR`.

## The round

Two messages carry it.

| Message | Body |
| --- | --- |
| RESTART_CALL | a nonce; a ballot, or 0; the member that should lead, or 0; the operator's order as far as the caller knows it; the caller's epoch descriptor |
| RESTART_ANSWER | the call's nonce; the nonce of the hold, or zero; the highest ballot promised; whether the member is stuck and whether it lost its store; its history as an offer, or none |

**The survey.** A call with ballot 0 only asks, and binds nobody. A stuck member that
got no quorum within `view_timeout_ns` sends one to every member of its group, and again
each `view_timeout_ns`. So does a member that has an operator's order. When the answers
meet the conditions above, the member that should lead is the full member with the best
offer, the lowest ID among equals; if no full member offers anything, the full member
with the lowest ID. A member that finds itself calls a ballot. One that finds another
tells it, by a call that names it, and that member surveys for itself. A member that is
installing an epoch never leads.

**The ballot.** The leader picks the restart number after the highest one in any view or
promise it was told of. The ballot is the first view of that number whose primary the
leader is. It stores and flushes its own promise before it calls.

**The promise.** A member that gets a ballot promises it if the ballot's restart number
is higher than that of its own view and of every ballot it has promised, or if it is the
very ballot that it promised last. It stores and flushes the promise, then answers.
Otherwise it answers with the highest ballot it promised, and the leader starts over above
that. So no number is promised to two leaders.

A member that has promised *holds*. It sends no vote, no acknowledgment and no answer to
a recovery, counts none, and finishes no recovery and no installation of an epoch. It
answers requests with BUSY. Its history stands still, and it serves the history that it
offered. The hold ends with

- the outcome: any message of a restart number that is at or above the ballot's;
- a higher ballot that it promises;
- a call with ballot 0 from the member that it holds for: that round is given up;
- `view_timeout_ns` without a call for its ballot: the leader is gone.
- its own crash.

Then a member that was NORMAL or changing view goes on as before, and a recovering one
starts its recovery anew, with a fresh nonce. The promise itself stays in the store.

**The decision.** The leader repeats its call every `heartbeat_ns`. Once every member
that counts has promised the ballot, it asks them all once more, with a fresh nonce, and
decides on those answers alone. An answer counts only if it names the same hold as that
member's answer before the question was sent. So there was one moment, the one at which
the last question was drawn, when all of them held. If the conditions still hold then, the
leader decides. If not, if a full member now offers a better history than its own, if it
hears of a restart number that it didn't know when it chose the ballot, or if a member
stays silent for `view_timeout_ns`, it gives the round up: it sends a call with ballot 0 to
every member. Then it joins the later number, or the survey goes on.

**What wins.** First find the best whole offer: highest last normal view (restart number
first), then longest log, then lowest member ID. A witness's history counts only if the
leader can install it: its checkpoint is a remote anchor, so the leader's log must hold
the closing entry or the witness's log must begin at op 1.

An offer is *unfinished* once the member restores a base while joining a later restart
number and until the installation record is safe. This includes a restore that discarded
the suffix on a gap. A later hint alone has not changed the old history. An unfinished
member offers only the prefix through its working commitment, not the unchecked tail.
Among unfinished offers, take the longest trusted prefix, then the lowest member ID;
the old last normal view does not name the restored base.

An unfinished offer cannot beat the best whole offer unless its trusted prefix ends
strictly later. Equal ends favor the whole offer. Compare the best of each kind, not pairs
in arrival order. The survey, the check for a better full leader and the decision must
agree on what wins. The length test alone is not sufficient when the restored base can
predate a survivor's write (see below); the rule for that comparison remains open.

**The survived position.** For a whole winner, take the highest commitment among *whole*
answers with the winner's last normal view. That proves a prefix in the winner's own
history. If the whole winner predates an intervening installed number, it does not by
itself prove a report for clients of that number (see “What clients see”). For an
unfinished winner, install its trusted prefix but borrow no commitment from any other answer. Keep its own prior report
`(origin, survived)` only with evidence that the installed prefix through `survived` is
the same in every number the report covers. Otherwise report zero. A matching old view, a checkpoint
high enough to cover the position, or equal operation numbers with different writes is
not such evidence.

**The outcome.** The leader installs the winning history, stores a NORMAL record with the
ballot as its view and last normal view, and flushes it. The working commitment covers
the installed base; it is not evidence that a write at that position in an earlier
number survived. Only after the flush does the leader send START_VIEW, re-propose the
rest of its log and take requests. Commitment needs `q` members
as always, and each has flushed the new number before its first acknowledgment in it.

## Members that join a later number

A replica can join an installed later number whether it restarted, stayed up, or was cut
off. A same-epoch message of a later number from a known peer (current membership,
previous membership or seed) fences the old view. A member asks the group for recovery as
usual; a learner continues nonvoting discovery of the later history. A valid descriptor
for a later epoch follows the epoch fence and installation path. Learning the number is
not itself an offer or a vote: those still require the appropriate sender, nonce and other
round checks. No offer of an earlier number than the receiver knows can supply the history.

A member's recovery can use the later primary's complete, nonpartial offer without `q`
responses if the number is later than the member's last normal view, the member's stored
promise is no higher than the primary's view, and either the store is intact or it records
a promise in that very number. Otherwise recovery still needs `q` other members in the
same view, including its primary. A witness joining a later history does not wait for the
extra `f + 1` full-member checkpoint responses of ordinary recovery; the selected later
history supplies its anchor. The shortcut relies on retained evidence about voting.
Even under `VSR_REPLICATED`, the joining replica flushes the installation record
that advances the restart number of its last normal view. The ballot promises of
the planned restart round are separate.

**Nothing from an earlier number counts as committed** until it has been compared. A
member may hold operations that are gone, also ones that it applied and knew to be
committed. It keeps its data until the comparison shows what to drop, so that a second
crash doesn't leave the leader as the only copy. It starts from one of three bases:

1. Its own checkpoint, if the new history vouches for it: both logs hold the entry that
   one of the two checkpoints closes with.
2. Otherwise the checkpoint of the new history, using its image if rebuilding a full replica.
3. Otherwise, if the new history has none, the empty state.

The local checkpoint must be at or below the selected commitment and usable in the target
role. The replica issues a RESTORE even if it keeps that same checkpoint. The RESTORE sets
the working commitment to the base's op and replaces the client table with the base's, so
an answer to an operation that is gone is not repeated. The suffix stays if it begins at or
before the entry after the base. A gap discards it. A full replica installs the base;
a witness changes only its anchor and protocol state. The replica compares retained entries,
keeps the common prefix, replaces the divergent suffix, and replays the selected commitment.

In one live incarnation, the old public `(restart, survived, committed, applied)` stays
visible during the rebuild, even if the working storage and application have gone back.
The tuple switches to the later history when its installation record is safe: NORMAL for a
member (with INSTALLED if completing a handoff), or a nonvoting record for a warming learner.
The record takes the selected offer's report and clears `partial`. A crash before it is safe
resumes from whatever revision storage recovered: if that revision still names the old last
normal number, the replica must select and compare again before joining. It does not
recover the previous incarnation's in-memory status.

## Why the old number is over

At the moment at which all members held, more than `f` of them were RECOVERING and had
dropped every answer they had been given.

- No quorum can act in an earlier number again. To vote or acknowledge, one of the
  recovering members must recover first. For that it needs `q` NORMAL members of that
  number, and fewer than `q` members are left that aren't recovering. A crash changes
  nothing: such a member starts RECOVERING again. A member that installs an epoch isn't
  counted among the recovering ones, so it may become NORMAL later without harm.
- The shorter way, by the answer of a primary alone, is closed for them: they have
  promised a ballot above every number that they know.
- So everything that was ever committed was committed before that moment, and the answers
  come after it. A committed operation is in the offer of each member that acknowledged
  it, unless it was lost with the power.

Within a restart number, a whole history of last normal view `v` holds everything
committed in a lower view: the NORMAL record follows the starting history, and a crash
keeps a prefix of what was stored. Whole histories of one last normal view are prefixes
of one another. Neither argument identifies a foreign base by its old last normal view.

Two leaders can't both decide the same number, since the members that promised it to one
refuse the other, and any two sets of `q` members share one. If two decide different
numbers, the later one's answers include a member that promised the earlier number. Either
that member had joined it and offers what it kept, or its later promise prevents it
from joining that earlier ballot. A promise by itself does not identify a stored prefix.

## Why a survivor's acknowledgment is enough

Let `S` be a member that never went down and whose answer is part of the round. Let it have
acknowledged an operation in view `u`, the one in which the operation was committed, or in a
later one. An acknowledgment needs a NORMAL member, so the last normal view `s` of `S` is at
least `u`. First consider the best whole offer, assuming `S` can offer its history whole
and the leader can install it. For whole histories in the same restart number, `S` still
holds the operation and the best whole offer's last normal view `w` is at least `s`:

- **`w = s`.** Both histories are of one view, so one is a prefix of the other. The winner's
  log end isn't the lower one, so it holds the operation.
- **`w > s`.** The operation was committed in a lower view than `w`. The `q` votes that
  began view `w` include one of a member that had acknowledged it, so the history with which
  view `w` began holds it. The winner stored its NORMAL record of view `w` only after that
  whole history. A store recovers a complete prefix of its transactions, so a disk that kept
  the record kept the history before it. What such a disk may have lost came later in view
  `w`, and `S` had acknowledged nothing there.

The round runs in one epoch. An operation of an earlier epoch lies at or below the boundary,
which every whole history of that epoch holds.

For an unfinished winner one needs another step. Call the protected write `X`. If the
source of the trusted prefix already held `X`, its end beyond the best whole offer's end
puts `X` inside the prefix. Across successive restart numbers the argument must carry
`X` through each intervening decision after it was acknowledged: if `S` supplied an
eligible whole answer then, that decision had to preserve `X` too. If `S` was named gone,
its answer was not part of that decision. But even participation in every round cannot
carry `X` backwards into a number that ended *before* `X` was written.

For example, take five full members (`f = 2`). L, A, B and S install number 1 at genesis.
With S cut off, L, A and B commit `Y` at op 1 and continue through op 10. P restores L's
checkpoint at 10 while joining from number 0, then stops before installation. L loses its
store; A and B restart retaining only their installed histories at genesis. An order names
P gone. The other four answer, three stuck, and restart empty in number 2. A, B and S now
commit a different `X` at op 1; S acknowledges it to the answering primary. A and B
restart. P returns with its unfinished number-1 base. Before it joins number 2, all five
answer a survey, with P, A and B stuck. No whole history goes past `X`. P's trusted prefix
is longer but contains `Y`, not `X`. S never went down or was named gone. Reporting zero
would protect reads from a false claim, not preserve the write. This is why length alone
cannot settle this round.

The survivor guarantee excludes two cases in which `S` cannot supply an installable
whole offer ("What wins"):

- `S` is a witness, and the leader can't install its history.
- `S` had restored a base in an unfinished installation.

An acknowledgment in an earlier view than the one that committed the operation isn't enough.
`S` may have been cut off since. The members that committed the operation in view `u` can
lose that view with the power, while another disk kept a view between the two that began
without the operation. That disk's history wins. `S` can't tell the operation from one that
was never committed.

That takes `f >= 2`, and so `n >= 5`. The primary to which `S` acknowledged the operation had
stored it before it sent it, so at least two members hold it. A view that begins without it
needs `q` votes from the others, and `n - 2 >= n - f` only if `f >= 2`. With `f = 1` each
later view has a holder among its voters and begins with the operation. That primary can't
forget it in a restart either: it recovers only with the answers of all the others, `S`
among them.

With five members, 1 to 5: member 1 leads view 0, and only 5 acknowledges the operation
before it is cut off. Members 2, 3 and 4 elect 2 in view 1, without the operation, but only
2 becomes NORMAL there. Members 1, 3 and 4 then elect 3 in view 2. The history of 1 wins that
vote, so the three commit the operation, and the client is answered. Members 1 to 4 lose
power, and all that 1, 3 and 4 stored in view 2 is lost, while the disk of 2 kept its NORMAL
record of view 1. The history of 2 wins the round, and the operation is gone.

## A crash during the round

- **A member crashes before its promise is flushed.** It has answered nothing.
- **A member crashes after it.** The leader misses it in the last question and gives up
  after `view_timeout_ns`, or meets a hold with another nonce and asks again. The member
  starts RECOVERING and answers the next call.
- **The leader crashes before its NORMAL record is flushed.** It has told nobody. The
  members stop holding after `view_timeout_ns`, and the next round uses a higher number.
  The promise that the leader flushed keeps it from calling the same ballot again.
- **The leader crashes after it.** If the disk is intact, its installed history is whole
  in the new number, as are the copies of members that finished joining it.
- **A member crashes while it joins.** Before the RESTORE the old whole history can still
  be offered. After RESTORE and before installation the store offers an unfinished prefix,
  even if nothing follows the base. The member must select again to join.
- **Everything goes down again.** The members answer once more under the same comparison
  and report rules. A whole history with nothing newly known committed keeps its previous
  report. An unfinished winner cannot repeat a report it cannot prove.

## An outage in the middle of a membership change

The round runs in one epoch, among the members of that epoch's group. Two rules
already apply under `VSR_REPLICATED` and make sure that it is the right one
([Epoch handoff and witnesses](protocol-epoch.md)):

1. **A record that another member may rely on is flushed first.** A replica flushes the
   record with which it first holds a new epoch's boundary as committed, before it sends
   START_EPOCH or NEW_EPOCH for it. The full old primary waits for that same flush
   before sending the final COMMIT or PREPARE that tells old members the RECONFIGURE
   has committed. Both messages still name the old epoch and view. At that point
   the primary's disk holds the new descriptor and full history through the committed
   boundary. A witness can learn the commitment first without becoming the only
   donor after a power cut: the full primary can still supply the payloads after
   reboot. A replica flushes its INSTALLED record before it votes in the epoch or
   sends EPOCH_STARTED.
2. **A restart with an intact store owes a recovery only where the replica may have
   voted.** That is the epoch of its store, if the store says INSTALLED or STEADY there and
   the group names the replica. Otherwise it resumes what it was doing, as a durable restart
   does: it goes on installing the epoch, serving as a donor, or warming up. A replica that
   lost its store owes the recovery in every epoch, as before.

So whoever was told of an epoch can rely on a disk that holds its boundary and
on the old primary's full history through that boundary. What follows:

- **No surviving store records the new epoch's commitment.** With intact disks, nobody
  could have announced it. The old group needs the restart round. Its winning history may end
  in the RECONFIGURE, which the leader then commits, or lack it, in which case the change is
  gone with the other lost operations.
- **A surviving store records the new epoch's commitment.** Its replica answers the
  members of the old epoch with NEW_EPOCH, also while recovering, so that the planned
  round cannot collect every answer in the old epoch.
- **At most `f` members of the new group restart with INSTALLED or STEADY records.**
  If the other members have intact stores and owe no lost-store recovery, they never
  voted there and can resume installation. An INSTALLED member in quorum recovery
  can serve the boundary prefix as a partial offer for installation only, provided
  its checkpoint is not past the boundary. With intact stores this window could not
  have committed a post-boundary operation: fewer than `q` members could vote. The
  handoff can finish using ordinary recovery without a group restart round.
- **More than `f` restart with INSTALLED or STEADY records.** They need quorum recovery
  and are stuck. The planned round runs in the new epoch. A member that is still installing takes part: it promises and holds, but
  offers nothing until it has the boundary, and isn't counted as stuck.

A member without a store whose seed names an epoch past 0 knows no descriptor of it. It
takes the one that the call brings, if the call's group is the one its seed names, stores it
with its promise, and takes part as a member that lost its store.

A member that joins a later number isn't kept waiting by a RECONFIGURE at the end of the
history it takes, as a recovery is: it never voted in an epoch of that number.

## What clients see

Every reply carries the view, and so the restart number. `vsr_status` reports the number
and the survived position; operations after that position, from before the restart, may be
gone.

A read barrier carries the restart number under which its `min_op` was seen. After the
usual state and role checks, a replica compares it with the number of its last normal view:

- A zero `min_op` names no dependency, so its number is ignored. A position from the
  replica's own number is also served as usual.
- An earlier position is served as usual only if its number is at least the local report's
  `origin` and `min_op` is at most `survived`. Otherwise the replica replies
  `VSR_REPLY_RESTARTED` at once, even if the new history has already applied past `min_op`.
- A later number is still ahead, even when `min_op` is already applied in the replica's
  history. The read waits as for an unapplied position.

The report covers a continuous range; it cannot skip an intervening number. For example,
A alone retains a commitment to X at op 1 in number 0. An order names A gone. Four other
members decide number 1 from empty histories, three install it and answer Y at 1, and
then those three lose their stores. The fourth retains its promise of 1 but did not join.
All five can now answer a lossy order for number 2. A is the best whole copy, yet its
commitment to X is not evidence for a read of Y from number 1. No number was reused.
How the round certifies the range in this case is open; the read must not succeed.

The ordinary rules for granting a read still apply. The restart checks apply to both
causal and linearizable reads, at admission and again before emitting a read fence. A
pending read is rejected with `VSR_REPLY_BUSY` when the replica leaves NORMAL to join a
later number; it does not carry over to the new history.

A request whose outcome was unknown at the outage is retried as always. If its operation
was lost, it executes once in the new history.

## What this does not cover

- An operator who names a member as gone that still runs, or that comes back, can lose
  operations that no member in the round still holds. The member follows the group when it
  is back.
- If every disk that knew a restart number is lost, the number can be used again.
- If the only members of the old group that had flushed a membership change lose their
  disks, or are named as gone, while the rest lose it with the power, the old group can
  restart beside the new one. A member whose store names a later epoch than the one in which
  its group restarted doesn't follow: it must be started again without its store.
- A member that is cut off counts as one that hasn't answered. The group waits for it, or
  for an operator's word that it is gone.
