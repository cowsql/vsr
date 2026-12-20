# Epoch handoff and witnesses

This page belongs to the [protocol contract](protocol.md): how a membership change is committed, handed off and retired, and what witnesses retain.

RECONFIGURE is an ordinary client request whose body names the next membership.
Its boundary is committed by the old group. START_EPOCH and NEW_EPOCH describe
that committed boundary; an uncommitted proposal cannot introduce an epoch.
The next epoch starts at the next log position after the boundary. Its
initial view is `VSR_VIEW_FIRST(number)`, where `number` is the larger of
the local view's restart number and the one in the view announcing the
committed boundary. For a locally committed boundary the local view supplies
the number. The last normal view resets its count but keeps its own restart
number until installation. The new membership may be disjoint and may change
`f` or member roles. Commitment of the boundary can be learned in any state,
including VIEW_CHANGE or during log selection, because its quorum was
collected in the old epoch. Entering the
epoch abandons every old-epoch round: no old-epoch vote, offer, or pending
acknowledgment carries over. A replica that already holds the complete history
through the boundary in the same restart number installs directly, exactly
as it would from NORMAL. A later restart number cannot use the old commitment
as evidence that it holds the boundary. It fences the old epoch first and,
if still a member or learner, transfers the selected history before it can
record installation. A replica left out can retire without that history.

Learning a later epoch does not pay a lost-store debt. A replica that still
owes recovery there restarts it against the learned epoch's membership and
quorum, instead of installing one donor's history. Each further epoch
learned meanwhile restarts it again. With an intact replicated-mode store,
the restart debt applies only in the stored epoch: no replica could have
voted in a later one without flushing its INSTALLED record. An old-epoch
member learning the boundary, a restart resuming an unfinished installation
with no debt, or a learner that owes no recovery can install from one donor
([protocol.md](protocol.md) "Restart and persistence").

Two more use that transfer without paying what they owe. A replica that the
learned epoch doesn't name casts no vote there: a removed member needs only the
history through the boundary in order to retire, and a learner only follows the
group. In a learned epoch with `f = 0` the recovery quorum of `n` responses from
`n - 1` peers can never form, and every quorum of that epoch is its whole
membership: any other member took part in every decision of that epoch in which
the replica could have voted, so one such member's whole log holds every entry
that was committed there. It can lack an entry that the replica proposed, as the
primary of the same view, and that was never decided. Leading that view again,
the replica can propose another entry at that position, and members can then
commit different entries
([open/faultless-primary-reuses-op](design/open/faultless-primary-reuses-op.md)).
A group with `f = 0` doesn't tolerate the loss of a member's state, and this
transfer doesn't change that. Either still owes the recovery in the next epoch
that names it and tolerates a fault, unless it has settled as a learner meanwhile
([protocol.md](protocol.md) "Restart and persistence").

A quorum recovery doesn't complete in an epoch while the recovered history ends
in an uncommitted RECONFIGURE. That boundary may have been committed before the
crash, and the member may have voted in the next epoch: whoever could say so has
left for that epoch and no longer answers in this one. Entering it again with the
history through the boundary would forget what the member acknowledged there. So
it stays RECOVERING and asks again. The `q` members that answered it can settle
the boundary without its vote. If they commit it, the member learns the next
epoch and installs or recovers there according to its debt. If log selection
discards it, the next answers no longer hold it and the recovery completes.
Nor does it complete when the recovered history already shows that the boundary
committed: the member enters the next epoch instead. A recovered
history without a RECONFIGURE proves that the member never left the epoch, because
a boundary committed before the crash is in every history recovered after it.

An epoch installation may fetch from any full member of either group that
offers the history through the boundary, a removed donor still TRANSITIONING
and a donor that is changing view included. The replica copies the donor's whole
log and enters the donor's last normal view, never the one the donor is changing
to. It records that view only once it has the whole log; until then its view in
the new epoch is its initial view. An INSTALLED donor in quorum recovery may
instead offer only the committed prefix through the boundary, provided no
checkpoint it offers is past the boundary. This partial offer uses the
initial view as its last normal view; it endorses neither a pre-crash view
change nor a post-boundary tail. Only epoch installation accepts this
exception, not catch-up, warm-up, recovery or view change. Warm-up rotates
through the full members of the membership it knows, and takes only a
NORMAL one's history. Neither is bound to the peer that
announced the epoch, and after a bounded number of unanswered chunk fetches each
reselects its history from the next member, since a removed donor retires once
the new group is ready and a crashed one may never return. An epoch installation
within the same restart number asks no other member if what it has copied is
committed through the boundary and the replica owes no recovery: it goes on
with that, in the epoch's initial view. A recovery keeps its highest-view
primary as the sole authoritative source. Within one number, a witness made
full selects no history whose checkpoint ends short of its own log. An
installed full member that is asked takes one at the boundary or later, also
while it changes view. In a later number the witness can discard an older
log that doesn't continue the selected base.

These quorums bound what a reconfiguration may propose. A member of the new
group that still owes quorum recovery there needs `q` responses from that
epoch's other members, and handoff readiness needs `q` promises. A new
membership that tolerates fewer failures than the number of such members it
names can therefore never recover them or reach STEADY, and by then the old
group takes no more writes. An intact replicated-mode restart of a learner
or a member of the old group does not by itself create debt in the new epoch.

A learner that, at the proposal, isn't in the epoch the RECONFIGURE ends is as bad:
every member that it would take a later epoch from may have retired, so it may never
promise.

The adapter that authorizes RECONFIGURE must not propose a membership while more of
its members than its `f` are unavailable: down, without recoverable state, or such a
late learner ([vsr-api.md](vsr-api.md) "Initialization"). The core cannot tell a slow
member from one that lost its state and does not reject such a proposal. A member without state whose group tolerates it, even
the designated primary of the new epoch, recovers once the installed members,
which are NORMAL, answer it; when it is that primary they change view first,
since only the primary of the highest view supplies the offer.

An authenticated peer already known in the receiver's current membership or
seed may report a later committed epoch, including a jump over compacted
intermediate epochs. This relies on the crash-only, non-Byzantine peer model;
self and unknown unsolicited senders cannot introduce such knowledge, and a
report of exactly the next epoch must name the receiver's current membership
as its previous group. A reported boundary below the receiver's committed
position contradicts its history and fences it with `VSR_FAILURE_INVARIANT`.
Learning metadata preserves the local committed floor. When the boundary is
not yet locally committed, a receiver with local state first persists a
RECOVERING record in its own epoch, which ends its votes there, then adopts
the descriptor in phase TRANSFERRING and stays nonvoting until it verifies and
installs the required history. Locally proposed RECONFIGURE requests name
exactly the next epoch; the primary answers any other with INVALID. Under
both durability policies, START_EPOCH and NEW_EPOCH wait for a flush of the
first local record of the new epoch with its boundary committed. This lets a
replica that later asks about the old epoch learn of the new one even after
power loss, if the store holding that record survives. The old primary also
waits for its new descriptor and committed boundary to pass the same flush
before it sends the final old-view COMMIT or a PREPARE carrying the final
commitment. These messages still name the old epoch and view. A witness can
learn and persist the new epoch from either, so a full donor must be able to
restart from its own disk already.

A lost handoff announcement strands nobody who asks a replica of a later epoch.
That replica answers with NEW_EPOCH:

- a GET_STATE or GET_LOG of an earlier epoch, which is what discovery sends,
  whoever sent it;
- a START_EPOCH of an earlier epoch, whoever sent it: the sender still waits for
  that epoch's promises or history, and those who owed them have moved on;
- any other message of an earlier epoch but EPOCH_STARTED and NEW_EPOCH, if its
  sender is in the replica's current or previous group.

So a RECOVERY from a member that only older groups name, or from a learner, which no
group names, gets no answer. A RETIRED replica answers nothing.

So a replica can't find its group through members that have all left it. While its
epoch is older than its seed's, it sends that GET_STATE to the members of its seed in
turn, one each `retry_ns`, in any state but STARTING, RETIRED and FAILED and beside
whatever round it runs. An answer from its own epoch matches no discovery and is
dropped. The host starts a replica again with a seed that names a current member
([vsr-api.md](vsr-api.md) "Initialization").

`vsr_epoch.phase` is local materialization/retention progress, independent of
NORMAL or VIEW_CHANGE. TRANSFERRING prohibits voting. Once installed, a new
member can enter NORMAL with phase INSTALLED and contribute to new-epoch
quorums, but only after its INSTALLED record is durable under either policy.
A full member first rebuilds application and completed-client state through
the boundary; a witness retains the protocol history and required remote
checkpoint coverage. EPOCH_STARTED also waits for the INSTALLED record to be
durable. It promises that this coverage will be retained until safe successor
coverage exists. It is sent to both groups and retransmitted in response to
START_EPOCH. A current member that has already promised also answers
START_EPOCH from an authenticated learner outside both groups with the same
promise, unicast to that sender; this retransmission adds no vote and no
retention obligation beyond what the member owes the two groups. It is never
sent merely because a replica knows the membership.

Each replica, including a learner, establishes STEADY after collecting the
required distinct EPOCH_STARTED promises or learning a later committed epoch
that necessarily follows that handoff. The next epoch's boundary committing
in the current epoch is such evidence, because its primary admitted it only
after its own STEADY: a member or learner that commits it before collecting
its promises finishes the handoff locally and enters the next epoch, and a
removed donor retires through it. A local durable STEADY record survives
restart. A peer's phase alone does not establish the receiver's installation or
retirement. Within a restart number, readiness collection is independent of the view
count. Learning a later restart number clears the collected promises; messages
from earlier numbers cannot supply them. Until STEADY, the next RECONFIGURE is rejected
with BUSY.
CHECK_EPOCH may commit but cannot execute successfully before its target is
ready: an earlier epoch, or the current one once STEADY is durable. Until then
the application of that entry, and of every later one, waits; a duplicate
answered from the completed-client table waits the same way, so it cannot
bypass the retention fence. A CHECK_EPOCH whose target exceeds its request's
epoch is answered with INVALID.

Removed members serve as donors while TRANSITIONING, then persist retirement
and become RETIRED. A member that learns a later committed epoch which names it in
neither group, though its own configuration does, has no handoff left to serve:
an epoch is proposed only after the handoff into the one before it finished, so
some group without this member holds the whole history. It ends its own epoch as
above, records its retirement with the learned epoch in phase TRANSFERRING,
copies none of that epoch's history, and becomes RETIRED. A replica that was
admitted and removed while it was away knows no configuration that names it: it
goes on as a learner, and the host stops it. A learner that installs through
the boundary is never retired: at STEADY it resumes nonvoting warm-up in the
learned epoch and awaits logged admission. Warm-up is continuous: an idle
learner periodically rediscovers the members it knows, catches up to their
latest committed position, follows a later committed epoch it learns of, and
establishes STEADY there by collecting the same promises, so the transfer
required at admission stays small. While it owes a quorum recovery, it takes
turns with asking a quorum of the group to settle that ("Restart and
persistence"), so it also follows a group that has no quorum to answer. A
learner never votes, acknowledges preparation, or answers recovery or read
probes. A full member demoted to witness retains its full donor state through
handoff; its materialized `status.role` can therefore remain FULL while the new
membership permits only witness voting. It cannot lead or serve application
reads in that epoch. A promoted witness cannot vote as a new full member or
become primary before reconstruction. No role change or restart permits
dropping coverage still promised to the old or new group.

Full members retain an application/client checkpoint and all subsequent needed
log entries. A witness can trim through position `k` only after `f + 1` full
members in the responsible configuration advertise retained checkpoints at or
beyond `k`. They need not advertise the same snapshot ID. CHECKPOINT identifies
the sender's own retained image; forwarding a remote anchor is not an ownership
advertisement. Coverage promises are monotonic within a restart number: replacing an image
must preserve at least its recoverable prefix. Coverage is collected afresh in
a later number. Recovered witnesses reacquire advertisements
before extending trim coverage; they cannot treat their remote anchor as a set
of fresh promises.

A witness that installs a remote anchor in a state transfer needs no promises. If
it holds the entry the anchor closes with (same epoch, view, and op), it keeps
its retained prefix instead. Otherwise it never prepared that entry, and the
quorum that committed it holds the prefix without this witness. A witness in a
transfer defers adopting an advertised anchor until that transfer completes.

A witness that lost its state can't know what it prepared: it may have been in
every quorum that committed the prefix. So its recovery installs a remote anchor
only once `f + 1` full members, the primary among them, have answered in the
recovered view that they hold the history through the anchor. Until then it stays
RECOVERING, one of the `f` members the group can do without, and asks again. The
wait ends once enough full members are back and have caught up, which they do
without this witness. If a full member that the count needs never returns, the
witness waits until a RECONFIGURE replaces that member. This additional
prefix wait does not apply when the witness joins a later restart number.

A full member that keeps its state and holds the entry a selected checkpoint
closes with keeps its own prefix too, and doesn't fetch the image. The prefixes
are the same, and the only copy of that image may be gone with its owner.

During handoff within one restart number, old promises remain binding until
new coverage is established.
This rule permits a quorum containing mostly witnesses without losing the
application state needed by a future full primary. It can require an unavailable
full member to recover before donor retirement, even when a voting quorum is
already processing commands.
