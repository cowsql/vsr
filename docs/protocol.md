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
("Preparation and view change"). Ordinary recovery requires `q` responses
from other members, including the primary of the highest reported view.
Joining a later restart number can use the [primary-only exception](protocol-restart.md#members-that-join-a-later-number).
Read confirmation requires `q` voters including the primary. Handoff readiness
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
Duplicate senders count once. Within one restart number, a conflicting peer
message cannot overwrite a committed entry; irreconcilable authoritative
histories fence the replica with `VSR_FAILURE_INVARIANT`. Joining a later
number uses a [separate installation path](protocol-restart.md#members-that-join-a-later-number).

A 64-bit view has a 24-bit restart number above its 40-bit count.
`VSR_VIEW_RESTART(view)` extracts the number, and `VSR_VIEW_FIRST(number)`
starts its view range. The primary is the full member at `view % full_count`
in sorted-ID order, using the whole view. No message can appoint another
primary. Learning a higher view fences the old view before any response
endorsing the new one. Learning a committed later
epoch fences the earlier epoch; it does not establish local catch-up.
A persisted RECOVERING/TRANSITIONING hard state may record that later descriptor
with phase TRANSFERRING even when its boundary exceeds local commitment. Such a
record grants no vote. A durable restart resumes a TRANSITIONING record as an
unfinished installation and a member's RECOVERING one as quorum recovery in
the recorded epoch. A RETIRED record may hold such a descriptor too: a member that
the later epoch left out needs none of its history ("Epoch handoff and
witnesses"). A nonvoting RECOVERING record whose view is in a later restart
number than its last normal view may also lag the known boundary, even in a
STEADY epoch: a RESTORE may have put its working commitment at an earlier
base. Log offers always describe an actually available complete history. Epoch discovery can skip obsolete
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
never exceeds it. On entering a new epoch the counters within the restart
numbers reset (see [Epoch handoff and witnesses](protocol-epoch.md)). A local
view increment that would enter another restart number fails with
`VSR_FAILURE_EXHAUSTED`; `UINT64_MAX` remains reserved even in the final
number. Missing chunks do not authorize changing the selected history.
An expired revision forces renewed protocol validation. A view change can be
retried at a higher view when its primary or required offers remain unavailable.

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

The core screens traffic by restart number and can [join an installed later
history](protocol-restart.md#members-that-join-a-later-number). It does not
start a whole-group restart or allocate a restart number, and admits valid
RESTART_CALL and RESTART_ANSWER messages without running the restart round.
The [handoff persistence rules](protocol-restart.md#an-outage-in-the-middle-of-a-membership-change)
can let an interrupted handoff finish, but cannot recover an epoch in which
too few members can answer ordinary recovery.

A durable restart restores the complete acknowledged storage prefix, including
identity, view fences, last normal view, commitment, and epoch metadata. Recovery
does not downgrade VIEW_CHANGE to NORMAL, undo RETIRED, or turn TRANSFERRING into
readiness. Application reconstruction precedes normal service on a full member.
In durable mode a member whose record is NORMAL, VIEW_CHANGE, or TRANSITIONING
restores that state from its own store without quorum recovery. Missing state
requires quorum recovery. A store whose identity names another cluster,
replica, or durability, one that the adapter refuses as written under other
options, or any store found by a NEW or JOIN start, fences the instance with
`VSR_FAILURE_IDENTITY`; recovered state that is well-formed but
inconsistent (bounds, a NORMAL record whose last normal view differs from its
view, or a boundary beyond commitment outside the nonvoting cases described
under "Authority and quorums") fences it with `VSR_FAILURE_STORAGE`. Rolling a store back behind acknowledged durability
is outside the storage contract. A damaged store counts as a lost one once the
adapter has taken it out of use: the member owes the quorum recovery below, and
counts against `f` until it completes. A replica in neither group of its
configuration is a learner: with a store it resumes nonvoting warm-up in the
persisted warming role, and without one it warms up from its seed again in the
role its start names. It never recovers from a group it does not belong to and
never persists a role its own validation rejects.

A replica that starts with RECOVER without a usable store may have voted in a
later group and forgotten it. It owes quorum recovery (`VSR_OWED_STORE`) even
if no group it knows names it. It pays the debt in the first epoch that names
it and has `f > 0`, unless it has settled it as a learner. The hard state keeps
that debt across epochs and restarts until it is paid; writing a new store
alone does not pay it.

With an intact replicated-mode store and no lost-store debt, quorum recovery
is owed only if the stored current membership names the replica and its
phase is INSTALLED or STEADY. It records that debt as `VSR_OWED_RESTART`,
and entering a later epoch ends it: a vote in that epoch would have required
flushing its installation record. Otherwise the replica resumes installation,
donor service or learner warm-up without new debt. A learner with an intact
store recording no lost-store debt, or one started with JOIN, owes nothing
(`VSR_OWED_NONE`).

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
again. The next hard state records that nothing is owed. If a crash loses that
record but keeps an earlier one with the debt, the learner still owes it.

A replica that owes recovery in its current group enters RECOVERING even if
its local checkpoint is intact; a retained removal tombstone remains RETIRED.
A recovering replica does not vote, lead, acknowledge reads, answer recovery
requests, or offer a complete history for discovery: its pre-crash history
is not validated. An unfinished handoff has a narrow exception: an INSTALLED
replica in quorum recovery whose view and last normal view name the same
restart number may offer just the committed boundary prefix, marked partial,
for epoch installation only ([Epoch handoff and witnesses](protocol-epoch.md)).
It can also serve range fetches of a retained revision in the current restart
number, whose metadata and contents are fixed.
Recovery responses come only from NORMAL current members and echo a fresh
nonce. A member answers an authenticated learner too, which gives it no vote.
Non-primary responses have `state=NULL`, and their `number` is the last op the
sender has stored; the highest-view primary supplies the authoritative complete log
offer. Responses from different views, epochs or restart numbers are never
combined. A newly learned view, epoch or restart number invalidates
incompatible responses and restarts validation.

Within the same restart number, a recovering member may accept responses
from below its stored view: it may have called that view alone, while its
group stayed below. It selects the highest view it was told of in that number
and ordinarily needs `q` responses in that view, including the primary's.
A response from below its last normal view doesn't count ("Messages from
before a crash"), and a response from an earlier restart number doesn't
count even if the current number is not yet installed. Joining a later
number can use the [primary-only exception](protocol-restart.md#members-that-join-a-later-number).

The recovering member installs the selected checkpoint/log and restores client
and application state before participation. Within one restart number, if its
log holds the entry that the checkpoint closes with, it may rebuild from its
own older checkpoint and log. When joining a later number it first proves
that any local checkpoint it reuses belongs to the selected history. A
recovering would-be primary cannot recover from itself; peers must advance
to another view. If `f=0` and the ordinary quorum is required, the member
cannot obtain `n` responses from `n-1` peers and stays RECOVERING in that
epoch. Boot restore without quorum recovery is still possible when the
intact store permits it. A new cluster requires
explicit NEW startup with a new cluster identity and common genesis state.

The following table gives the storage prerequisites for externally visible
actions. In durable mode they are synchronized. Replicated mode ordinarily
requires only readability and relies on quorum recovery after a voting
member restarts. Two handoff records must also be durable in replicated mode:
the first record of a new epoch with its boundary committed, before announcing
that epoch, and its INSTALLED record, before voting or sending EPOCH_STARTED.
Joining a later restart number also requires synchronizing the installation
record that advances the restart number of the last normal view.

| Action | State that must precede it |
| --- | --- |
| PREPARE or PREPARE_OK | Identity, epoch/view fences, and the entire endorsed prepared prefix |
| START_VIEW_CHANGE or DO_VIEW_CHANGE | The new view fence and recovery metadata for the offered history |
| START_VIEW, READ_ACK, or a recovery response | The sender's eligible NORMAL state and any history the action endorses |
| APPLY or successful request reply | The committed log prefix and its commitment metadata |
| START_EPOCH or NEW_EPOCH | The new epoch recorded with its boundary committed |
| EPOCH_STARTED | The INSTALLED record and the promised recoverable coverage |
| CHECKPOINT advertisement | The advertised recoverable coverage, including local checkpoint content when used |
| CHECK_EPOCH success or donor retirement | Completed handoff recorded in local epoch metadata |
| Checkpoint publication followed by trim | Durable snapshot contents, then publication of the recovery anchor safe under the durability policy |

STORE completion establishes readability. SYNC establishes a durable transaction
prefix; out-of-order completions cannot create holes in either frontier.
In durable mode dependent actions wait for both. In replicated mode an
ordinary transaction becomes safe on STORE completion, but the safe prefix
stops before a required flush until SYNC covers it. In both modes a
checkpoint's SNAPSHOT_SYNC precedes its publication, so whatever
revision a crash brings back names a snapshot that is on media; no commit
waits for it. A snapshot whose SNAPSHOT_SYNC ends `RETRY` is dropped unpublished,
and another one is taken. Group commit and pipelining can satisfy many
prerequisites with one synchronization. A completed result is stored before its
successful reply; deterministic replay can reconstruct it from the durable
checkpoint and committed log without requiring a separate result flush.

## Messages from before a crash

Why no message of a replica's earlier run completes a quorum that its later run
does not support is in [Messages from before a crash](protocol-messages.md).

## Epoch handoff and witnesses

How a membership change is committed, handed off and retired, and what
witnesses retain, is in [Epoch handoff and witnesses](protocol-epoch.md).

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
lie entirely inside this range. Offers carry the restart report and `partial`
flag with their revision. The boundary-only offer for epoch installation has
`log_end == committed + 1`; complete offers use the store's retained log end.
A RESTART_ANSWER holds no entry chunk and its optional partial offer is also
limited to `log_end == committed + 1`. Witness offers may name a remote anchor;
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

A barrier refused for the replica's role or state is answered with NOT_PRIMARY
while the replica is NORMAL and BUSY otherwise, before checking its restart
number. A pending barrier that a view change invalidates gets BUSY or
NOT_PRIMARY, one that an epoch change invalidates gets NEW_EPOCH, and one
whose deadline passes while it waits for READ_READY gets TIMEOUT. Leaving
NORMAL to join a later restart number rejects pending barriers with BUSY.

A causal barrier runs only on a NORMAL full member and waits for `min_op`.
For both kinds of barrier, the caller supplies a committed position from this
cluster and the restart number under which it was seen. Carry the applied
position and the restart number from the fence's view into later dependent
reads. The local number is taken from the last normal view. A zero `min_op`
ignores the number, and a position in the local number needs no survival
check. An earlier position needs a number at least the local report's `origin`
and `min_op <= survived`; otherwise the replica replies `VSR_REPLY_RESTARTED`
immediately, even if it has applied past that position. A later number waits
like an unapplied position. The core checks the dependency at admission and
again before emitting READ_READY. See [What clients see](protocol-restart.md#what-clients-see).

Logging a read as a COMMAND remains available when the read must participate
in duplicate suppression or update application state.
