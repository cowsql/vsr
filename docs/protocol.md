# Protocol contract

This document defines the protocol obligations of [the public API](../include/vsr.h).
The [adapter reference](vsr-api.md) defines how external work fulfills them.
The base protocol is Liskov and Cowling's
[Viewstamped Replication Revisited](https://pages.cs.wisc.edu/~remzi/Classes/739/Papers/vr-revisited.pdf),
sections 4–7: ordered preparation, view change, recovery, checkpoint transfer,
and epoch reconfiguration. Witness retention, durable storage transactions, and
unlogged read barriers are additional contracts specified here.

## Authority and quorums

Let `q = n - f`, with `n >= 2f + 1`. Each quorum contains distinct voters from
one epoch. The local member counts only after satisfying the same prerequisites
as other voters. Thus two quorums intersect in at least `n - 2f` members, and
any quorum intersects a set of `f + 1` members. Full members and witnesses have
equal votes; only full members may lead or execute application commands.
Every membership, the seed and each RECONFIGURE body alike, lists distinct
members sorted by ID, at most `VSR_MAX_MEMBERS` of them, with `n >= 2f + 1` and
at least `f + 1` full members; the core rejects any other as an invalid input.

Preparation requires `q` votes including the primary. View change requires `q`
START_VIEW_CHANGE senders before DO_VIEW_CHANGE, then `q` DO_VIEW_CHANGE offers
at the designated primary, including its own, all in one of its voting rounds
("Preparation and view change"). Recovery requires `q` responses
from other members, including the primary of the highest reported view. Read
confirmation requires `q` voters including the primary. Handoff readiness
requires both `q` new members and `f + 1` new full members with recoverable state.

The adapter authenticates cluster and sender identity before submitting a
MESSAGE. Authentication also covers authorized learners and discovery peers;
restricting transport to current voters alone would prevent joining and disjoint
reconfiguration. Authorization to exchange state does not confer a vote.
Administrative authorization of RECONFIGURE and access control for application
commands belong to the adapter.

The core checks message type, epoch, view, sender role, ranges, and outstanding
round before using a message. Wrong-cluster, unauthorized-for-this-round, stale,
and unsolicited messages cannot advance protocol state. Structurally invalid
events return an API error without consumption; well-formed inapplicable
messages are consumed and ignored or answered with current epoch information.
Duplicate senders count once. A conflicting peer message cannot overwrite a
committed entry; irreconcilable authoritative histories fence the replica with
`VSR_FAILURE_INVARIANT`.

The primary is the full member at `view % full_count` in sorted-ID order.
No message can appoint another primary. Learning a higher view fences the old
view before any response endorsing the new one. Learning a committed later
epoch fences the earlier epoch; it does not establish local catch-up.
A persisted RECOVERING/TRANSITIONING hard state may record that later descriptor
with phase TRANSFERRING even when its boundary exceeds local commitment. Such a
record grants no vote. A durable restart resumes a TRANSITIONING installation;
a RECOVERING member owes quorum recovery only if the record says so. A RETIRED record may hold such a descriptor too: a member that
the later epoch left out needs none of its history ("Epoch handoff and
witnesses"). Only these explicit nonvoting combinations permit the local
history to lag the known epoch boundary; log offers always describe an
actually available complete history. Epoch discovery can skip obsolete
configurations using authenticated committed state, but membership hints alone
never establish recovery or voting readiness.

## Preparation and view change

PREPARE batches are nonempty, consecutive, and end at `message.number`.
`committed <= message.number`. Their entries may retain earlier proposal views
when re-proposed after view change. Newly allocated entries use the current
epoch and view; request identity and contents never change during retransmission.
COMMIT carries no entries and also acts as the idle heartbeat. A received commit
beyond local history is a catch-up target; local commitment advances only once
the prefix is present. A backup may store and acknowledge only the first entries
of a PREPARE, when its store has no room for more; the primary sends the rest
again. A primary never resends entries below its retained log:
a backup acknowledged below that log receives COMMIT and catches up through
state transfer. PREPARE_OK certifies a contiguous prefix in the envelope's
epoch and view, never mere receipt of a batch or transport completion.

Only the designated primary sends PREPARE, COMMIT, and START_VIEW. A backup
acknowledges only in NORMAL after installing that view's selected history.
START_VIEW_CHANGE and DO_VIEW_CHANGE fence old-view preparation.

START_VIEW_CHANGE is a call: its sender has entered the view. It carries a nonce
of its sender, whose incarnation names the run that calls. DO_VIEW_CHANGE is a
vote: it carries the sender's offer, whose revision names the run that votes, and
echoes the nonce of the last call the sender received from the view's primary. A
member votes once it holds `q` calls, its own and the primary's among them, and
again whenever the primary's nonce changes.

The primary counts votes in rounds. It starts a round when it holds calls from
`q` members, its own included, and again whenever it then receives a call from
a further member, or from another run of a member whose call it holds. Starting a
round forgets every vote counted, draws a fresh nonce, and sends the primary's
call again with it. A vote counts only when it echoes the round's nonce and comes
from the run whose call the primary holds; any other is dropped and changes
nothing. With `q` votes in one round, its own included, the primary selects.
"Messages from before a crash" says why both halves are needed.

Offers are
ranked by `(last_normal_view, log_end)`; commitment is the maximum known committed
position, including the receiver's. Ties describe the same history; choosing the
lowest source ID makes fetch scheduling deterministic. A selected log shorter
than that committed prefix is inconsistent: it is never installed, and the
replica fences itself with `VSR_FAILURE_INVARIANT`.

The primary fetches the complete selected history before entering NORMAL and
sending START_VIEW; a backup does the same before acknowledging START_VIEW.
`last_normal_view` advances only at that point; it equals `view` in NORMAL and
never exceeds it. Both reset to zero on entering a new epoch. Missing chunks do not
authorize changing the selected history. An expired revision forces renewed
protocol validation. A view change can be retried at a higher view when its
primary or required offers remain unavailable.

A member raises its view by a timeout only once a quorum, itself included, has
called for the view it is in: a view-change round's timer starts
`view_timeout_ns` after the round first holds START_VIEW_CHANGE from `q`
members, the member's own counted once its hard state for the view is stored.
Until then the round stays in its view and repeats its call. A NORMAL backup
that stops hearing its primary, and a catch-up or transfer whose source stops
serving, still go to the next view at their timeout. So a member that hears
nobody goes at most one view past the last view a quorum called for, and
stores that view once, however long it is away; its return moves the group's
view at most once. START_VIEW_CHANGE of a higher view moves its receiver to
that view, so connected members meet in the highest view among them, and a
view whose primary is dead is left at its timer once `q` members called for
it. Witnesses call and count toward `q`.

A member that waits for its disk (`vsr_status.waiting` names STORE, LOAD or
ROOM) stands aside: no timer of it starts a view, it sends no
START_VIEW_CHANGE or DO_VIEW_CHANGE, and as the view's primary it neither
votes nor selects. It still records calls and follows a higher view. As a
NORMAL primary it falls silent: it sends no PREPARE, COMMIT or START_VIEW,
proposes nothing and answers BUSY to every request that would wait for a
proposal or its commitment, so its backups elect after their view timeout. It
stays in its view, and once the wait ends its timers act and it leads again if
it still is that view's primary. A NORMAL primary that waits for its quorum
(QUORUM) answers such requests BUSY and proposes nothing until its commitment
advances, and goes on sending PREPARE and COMMIT. Falling silent is safe at
any moment: what a vote or an acknowledgement needs to have stored is
unchanged, and BUSY is no final answer. A primary loading a peer's next
entries sends it COMMIT with the lesser of its commitment and what that peer
acknowledged, which the peer holds.

After a view change, the new primary re-proposes any inherited uncommitted
suffix and collects current-view acknowledgments. An inherited RECONFIGURE at
the log end prevents further old-epoch proposals, including internal NOOPs.
While such a RECONFIGURE is pending, the primary answers every new request
with BUSY. If log selection discards an uncommitted reconfiguration, ordinary
proposals can resume. Once it commits, the old epoch accepts no further
entries. A request whose uncommitted entry log selection or a restored
checkpoint discards is answered with NOT_PRIMARY, so its client retries it at
the current primary.

## Restart and persistence

A durable restart restores the complete acknowledged storage prefix, including
identity, view fences, last normal view, commitment, and epoch metadata. Recovery
does not downgrade VIEW_CHANGE to NORMAL, undo RETIRED, or turn TRANSFERRING into
readiness. Application reconstruction precedes normal service on a full member.
A durable member restores NORMAL, VIEW_CHANGE, or TRANSITIONING from its store.
A durable, debt-free RECOVERING member stays fenced and asks peers for a later
descriptor without rewriting its fence. Missing state requires quorum recovery.
A store whose identity names another cluster,
replica, or durability, one that the adapter refuses as written under other
options, or any store found by a NEW or JOIN start, fences the instance with
`VSR_FAILURE_IDENTITY`; recovered state that is well-formed but
inconsistent (bounds, a NORMAL record whose last normal view differs from its
view, a boundary beyond commitment outside a transferring record) fences it
with `VSR_FAILURE_STORAGE`. Rolling a store back behind acknowledged durability
is outside the storage contract. A damaged store counts as a lost one once the
adapter has taken it out of use: the member owes the quorum recovery below, and
counts against `f` until it completes. A replica in neither group of its
configuration is a learner: with a store it resumes nonvoting warm-up in the
persisted warming role, and without one it warms up from its seed again in the
role its start names. It never recovers from a group it does not belong to and
never persists a role its own validation rejects.

A replica that lost its state may have voted in a later group than the one it
restarts with, and can't know it. So a replica that starts with RECOVER and has
no store, or only one kept in replicated mode, owes a quorum recovery, also when
neither its seed nor its stored group names it. Outside every group it knows it
warms up as any learner does. It pays with a quorum recovery in the first learned
epoch that names it, unless it has settled the debt before. The hard state records
the debt, so that a durable store written since doesn't hide it at the next
restart. A learner owes nothing in three cases: its durable store survived and
records no debt, it started with JOIN, which states that it never voted, or it has
settled.

A learner can settle the debt before any group names it. In a STEADY epoch that
doesn't name it, it sends RECOVERY with a fresh nonce to every member, and counts
the responses by the rules of a recovery: `q` of them from one view, the highest it
was told of, that view's primary among them. It stays WARMING, and copies the
primary's history to its end. If that history holds no RECONFIGURE of the epoch,
committed or not, the learner owes nothing any more. A boundary that was committed
before the nonce was drawn is in every history that `q` NORMAL members of the epoch
can answer with ("Messages from before a crash"). So the epoch hadn't ended when
this run began, and no earlier run voted in a later one. A RECONFIGURE that isn't
known to be committed may have been: whoever could say so may have left for the
next epoch. Then, or without those responses, the debt stays and the learner tries
again. The next hard state records that nothing is owed. A crash before that is
durable leaves the debt, as does every restart in replicated mode.

Replicated-mode restarts that can participate enter RECOVERING, even when a
plausible local checkpoint exists; a retained removal tombstone remains RETIRED.
A recovering replica does not vote, lead, acknowledge reads, answer recovery
requests, or offer its history for discovery: its view and last normal view
are unvalidated pre-crash metadata, and a discovery offer would let a peer
install them as a NORMAL history. It still serves range fetches of a revision
it published before recovering, whose metadata and contents are fixed.
Recovery responses come only from NORMAL current members and echo a fresh
nonce. A member answers an authenticated learner too, which gives it no vote.
Non-primary responses have `state=NULL`, and their `number` is the last op the
sender has stored; the highest-view primary supplies the authoritative complete log
offer. Responses from different epochs are never combined. A newly learned view or
epoch invalidates incompatible responses and restarts validation.

The view that a recovering member stored refuses no response: the member may
have called that view alone, while its group stayed below. It recovers in the
highest view that its run is told of, even one below the stored view, and takes
a lower view only once it holds `q` responses from it. A response from below its
last normal view doesn't count, since that view was established ("Messages from
before a crash").

The recovering member installs the selected checkpoint/log and restores client
and application state before participation. If its log holds the entry that the
checkpoint closes with, it may rebuild from its own older checkpoint and log. A recovering would-be primary
cannot recover from itself; peers must advance to another view. If `f=0`, an
absent or replicated-mode store cannot obtain `n` responses from `n-1` peers,
and the member stays RECOVERING.
Durable recovery with intact storage remains possible. A new cluster requires
explicit NEW startup with a new cluster identity and common genesis state.

The following table gives the durable prerequisites for externally visible
actions. In replicated mode, the same logical state must be readable, while
restart safety comes from quorum recovery instead of a mandatory flush.

| Action | State that must precede it |
| --- | --- |
| PREPARE or PREPARE_OK | Identity, epoch/view fences, and the entire endorsed prepared prefix |
| START_VIEW_CHANGE or DO_VIEW_CHANGE | The new view fence and recovery metadata for the offered history |
| START_VIEW, READ_ACK, or a recovery response | The sender's eligible NORMAL state and any history the action endorses |
| APPLY or successful request reply | The committed log prefix and its commitment metadata |
| CHECKPOINT advertisement or EPOCH_STARTED | The advertised recoverable coverage, including local checkpoint content when used |
| CHECK_EPOCH success or donor retirement | Completed handoff recorded in local epoch metadata |
| Checkpoint publication followed by trim | Durable snapshot contents, then durable publication of the recovery anchor |

STORE completion establishes readability. SYNC establishes a durable transaction
prefix; out-of-order completions cannot create holes in either frontier.
In durable mode dependent actions wait for both. In replicated mode the core
issues no SYNC, and dependent actions wait for STORE completion alone. In both
modes a checkpoint's SNAPSHOT_SYNC precedes its publication, so whatever
revision a crash brings back names a snapshot that is on media; no commit
waits for it. A snapshot whose SNAPSHOT_SYNC ends `RETRY` is dropped unpublished,
and another one is taken. Group commit and pipelining can satisfy many
prerequisites with one synchronization. A completed result is stored before its
successful reply; deterministic replay can reconstruct it from the durable
checkpoint and committed log without requiring a separate result flush.

## Messages from before a crash

A run is one start of a replica, named by its incarnation. Incarnations have no
order. A member that loses its state recovers from the others, perhaps into a
lower view than it had reached, while messages of its earlier run are still on
their way. At most `f` members are without their state at a time, but over time
every member can have restarted. This section says why no message of an earlier
run completes a quorum that the later run does not support.

**A view is established.** Let a primary select in view `v`, and let `T` be the
moment it drew that round's nonce. Each voter had called before `T` and voted
after it, in the same run, and a run that takes part never lowers its view: only
a recovery does, before it completes. So at `T` the `q`
voters were in view `v` together, and at most `n - q = f` members were below it.
From then on that set only shrinks. A member outside it that loses its state
needs `q` answers made after its restart; since `q > f`, one of them comes from a
member outside the set; and a recovery ends in the highest view it is told of,
so the member comes back in `v` or above. No quorum can form below `v` after `T`.
View 0 of an epoch is established from the start.

Both halves are needed. Votes that only name their run prove nothing about the
present: the primary may not know of a restart that another voter knows of. Votes
that only echo a nonce drawn on entering the view prove that each voter was there
at some time, not all at once: with five members, one can vote, crash, recover
below the view from the three others, and help commit there before the last of them
votes.

**A view that a member stored.** A member may have stored view `v`, because it
called `v` or voted in it, and recover after a crash from `q` members that answer
from below `v`. Then no vote of its earlier run counts in a round of `v`, neither
before nor later. If one did, the moment `T` of that round would precede the vote,
and so the crash, and from `T` on at most `f` members would be below `v`. But `q`
members answered from below it after the restart, and `q > f`. Fewer answers prove
nothing, so until it holds `q` of them the member keeps the view it stored. Its
last normal view is different: that view was established, so no quorum answers
from below it, and the member refuses a response that does.

**DO_VIEW_CHANGE.** The history selected for `v` holds every entry that `q`
members ever acknowledged in a lower view `w`. Some voter `X` is among them. It
acknowledged before the run that voted called, because from that call on it was
never again below `v`. From that acknowledgment to its vote, each history `X` held was of view `w`
or a higher one: its own log, one it installed, or one it recovered, and `w` was
established before `X` acknowledged in it. A history of view `w` that `X`
recovered was sent after the restart by the primary of `w`, which had the entry
before it sent the PREPARE. A history of a view between `w` and `v` holds the
entry by this same argument for that view. So `X` offered it, and so does the
best offer, whose last normal view is `w` or between `w` and `v`.

**PREPARE_OK** therefore counts whenever it arrives in its view. Its sender may
have lost the entry since, but it recovers it, or a later view that holds it,
before it votes again. A witness may recover it only as part of a checkpoint that
it names and doesn't hold, and then `f + 1` full members hold the entry before
the witness votes again ("Epoch handoff and witnesses").

**START_VIEW_CHANGE** of an earlier run can move members to a higher view, which is
always safe, and can start a round, which the vote of the later run then fails to
match. The later run's next call starts a round that it can complete.

**READ_ACK** echoes a nonce drawn after the read was admitted. If a higher view
had committed an entry by then, it had been established, at most `f` members were
below it, and fewer than `q` could confirm the lower view. A read of an epoch
can't miss a write of the next one either. The boundary was committed in some
view of the old epoch, and at most `f` members were left below that view. The
primary of that view was the first to know, and left the epoch with it. The
primary of a higher view inherited the boundary as its last entry, and a read
needs a committed entry of the current view, which can't precede it.

**EPOCH_STARTED** counts after its sender lost its state. Donors retire on `q`
promises, `f + 1` of them from full members, and at most `f` members are without
their state at a time. One that lost its state stays among those `f` until it has
recovered in the new epoch ("Epoch handoff and witnesses"), where every history
passes the boundary. So some full member always holds what was promised.

**CHECKPOINT** counts in the same way. A full member that has recovered holds the
complete history again, in its checkpoint or its log, through every position it
advertised, because that position was committed. Of `f + 1` full members that
advertised a position, at least one holds it at any time.

**RECOVERY_RESPONSE** echoes a nonce of the run that recovers, or that settles a
learner's debt. **START_VIEW**,
**PREPARE** and **COMMIT** state facts about an established view that stay true
after their sender crashed; a primary that lost its state never leads the same
view again, because only that view's primary could restore it. The exception is
an epoch with `f = 0` that it learns after the loss ("Epoch handoff and
witnesses"). **NEW_STATE** and **LOG** answer one fetch by nonce and name a
revision of one run.

## Epoch handoff and witnesses

RECONFIGURE is an ordinary client request whose body names the next membership.
Its boundary is committed by the old group. START_EPOCH and NEW_EPOCH describe
that committed boundary; an uncommitted proposal cannot introduce an epoch.
The next epoch starts at view zero and the next log position after the boundary.
Its membership may be disjoint and may change `f` or member roles. Commitment
of the boundary can be learned in any state, including VIEW_CHANGE or during
log selection, because its quorum was collected in the old epoch. Entering the
epoch abandons every old-epoch round: no old-epoch vote, offer, or pending
acknowledgment carries over. A replica that already holds the complete history
through the boundary installs directly, exactly as it would from NORMAL, with
no transfer: its phase stays TRANSFERRING only until it persists INSTALLED.

Learning a later epoch never substitutes for quorum recovery. A replica that
owes one, because it restarted without its state, in replicated mode or with an
outstanding recovery recorded on disk ("Restart and persistence"), restarts it in the
learned epoch, against that epoch's membership and quorum, instead of
installing one donor's history; each further epoch learned meanwhile restarts
it again. The single-donor transfer is reserved for a replica that can't have
voted in the learned epoch: a member of the old epoch learning the boundary, a
durable restart of an unfinished installation, or a learner that owes no
recovery.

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
("Restart and persistence").

A quorum recovery doesn't complete in an epoch while the recovered history ends
in an uncommitted RECONFIGURE. That boundary may have been committed before the
crash, and the member may have voted in the next epoch: whoever could say so has
left for that epoch and no longer answers in this one. Entering it again with the
history through the boundary would forget what the member acknowledged there. So
it stays RECOVERING and asks again. The `q` members that answered it can settle
the boundary without its vote. If they commit it, the member learns the next
epoch and recovers there; if log selection discards it, the next answers no
longer hold it and the recovery completes. Nor does it complete when the
recovered history already shows that the boundary committed: the member enters
the next epoch, still owing a quorum recovery, and recovers there. A recovered
history without a RECONFIGURE proves that the member never left the epoch, because
a boundary committed before the crash is in every history recovered after it.

An epoch installation may fetch from any full member of either group that
offers the history through the boundary, a removed donor still TRANSITIONING
and a donor that is changing view included. The replica copies the donor's whole
log and enters the donor's last normal view, never the one the donor is changing
to. It records that view only once it has the whole log; until then its view in
the new epoch is 0. Warm-up rotates through the full members of the membership it
knows, and takes only a NORMAL one's history. Neither is bound to the peer that
announced the epoch, and after a bounded number of unanswered chunk fetches each
reselects its history from the next member, since a removed donor retires once
the new group is ready and a crashed one may never return. An epoch installation
asks no other member if what it has copied is committed through the boundary and
the replica owes no recovery: it goes on with that, in view 0. A recovery keeps
its highest-view primary as the sole authoritative source. In either, a witness that
the epoch makes a full member selects no history whose checkpoint ends short of its
own log, and an installed full member that is asked takes one at the boundary or
later, also while it changes view.

These quorums bound what a reconfiguration may propose. A member of the new
group without recoverable state when the boundary commits, because it crashed,
restarted under replicated durability, or is a learner that still owes a quorum
recovery, rejoins only through quorum recovery
in the new epoch, which needs `q` responses from that epoch's other members,
and handoff readiness needs `q` promises. A new membership that tolerates
fewer failures than the number of such members it names can therefore never
recover them or reach STEADY, and by then the old group takes no more writes.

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
exactly the next epoch; the primary answers any other with INVALID.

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
quorums. A full member first rebuilds application and completed-client state
through the boundary; a witness retains the protocol history and required remote
checkpoint coverage. EPOCH_STARTED promises that this coverage is recoverable
under the cluster's durability policy and will be retained until safe successor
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
retirement. Readiness collection is independent of current view so view changes
cannot erase the obligation. Until STEADY, the next RECONFIGURE is rejected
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
advertisement. Coverage promises are monotonic: replacing an image must preserve
at least its recoverable prefix. Recovered witnesses reacquire advertisements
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
witness waits until a RECONFIGURE replaces that member.

A full member that keeps its state and holds the entry a selected checkpoint
closes with keeps its own prefix too, and doesn't fetch the image. The prefixes
are the same, and the only copy of that image may be gone with its owner.

During handoff, old promises remain binding until new coverage is established.
This rule permits a quorum containing mostly witnesses without losing the
application state needed by a future full primary. It can require an unavailable
full member to recover before donor retirement, even when a voting quorum is
already processing commands.

## Checkpoints and immutable offers

A checkpoint binds application state, the latest completed result per client,
and epoch metadata to a committed operation boundary. Its `view` is the original
proposal view of that boundary entry, not the view during capture. At genesis
the operation and view are zero. At a reconfiguration boundary its epoch metadata
names the new group; the boundary entry itself belongs to the preceding epoch.
The core preserves this boundary metadata across trimming.

A nonempty retained log is contiguous. In both recovered state and log offers,
`1 <= log_begin <= log_end`, `committed < log_end`, and
`log_begin <= committed + 1`. If `log_begin > 1`, a checkpoint is required with
`log_begin <= checkpoint.op + 1 <= log_end` and `checkpoint.op <= committed`.
An optional checkpoint at an untrimmed base obeys the same bounds. Entry chunks
lie entirely inside this range. Witness offers may name a remote anchor;
fetching the actual application snapshot requires a full donor.

One revision fixes its metadata, checkpoint identity, and complete logical log,
not just the attached entry chunk. GET_LOG and range GET_STATE address that
revision exactly; discovery alone uses revision zero. Nonces identify fetch
attempts, and responses match source, revision, epoch context, requested range,
and byte/count limits. A source changing view cannot silently substitute a
different revision. Source restart changes the revision incarnation.

Checkpoint replacement may make a witness's remote snapshot ID unavailable.
The receiver discovers another full donor and validates its checkpoint against
the selected committed history. A checkpoint beyond the selected offer's
committed position requires renewed protocol validation; it cannot be grafted
onto an unrelated suffix. Expiration never authorizes dropping a committed
entry. Active adapter snapshot readers hold their own references independently
of core offer expiration.

## Read barriers

A linearizable barrier first requires a NORMAL full primary with a committed
current-view entry following its inherited suffix. An ordinary command suffices;
an internal NOOP is proposed only when needed. After read admission, the
primary chooses a fresh nonce and a committed floor, and sends READ_PROBE.
Every acknowledgment matches that nonce, epoch, view, and floor exactly. A
backup responds only to its designated primary while NORMAL with a contiguous
prepared prefix covering the floor and its view fence established. Witnesses
can acknowledge; application execution on backups is unnecessary.

After a quorum confirms, the primary waits for application progress through
both the floor and `min_op`. A view or epoch change before READ_READY invalidates
the round. Reads admitted after the round starts cannot join it. The resulting
fence serializes application mutation until snapshot capture completes; a
subsequent view change does not invalidate a fence already granted. READ_READY
can therefore complete after leadership has changed, with the read ordered
before that change. No timeout or transport-send completion establishes a read
quorum, and no clock lease is assumed.

A barrier the replica cannot serve is answered with NOT_PRIMARY while the
replica is NORMAL and BUSY otherwise. A pending barrier that a view change
invalidates gets BUSY or NOT_PRIMARY, one that an epoch change invalidates
gets NEW_EPOCH, and one whose deadline passes before READ_READY gets TIMEOUT.

A causal barrier runs only on a NORMAL full member and waits for `min_op`.
The caller supplies committed positions from this cluster and carries the
returned applied position into later dependent reads. Logging a read as a
COMMAND remains available when the read must participate in duplicate suppression
or update application state.
