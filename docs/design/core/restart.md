# Restart of a whole group

Covers: nothing; [transition.md](transition.md) covers the module that installs histories and links this doc.
Contract: `include/vsr.h`; docs/protocol-restart.md
Tests: `tests/integration/restart_join.c`, `tests/regression/restart_join_base.c`

## Purpose

This doc describes screening and installation when a replica joins an existing later
restart number, and how the persistence rules let a handoff resume after an outage.
The survey and whole-group restart round do not yet run. The
[protocol contract](../../protocol-restart.md) gives the rules and their safety argument.

## Invariants

Invariants 1–4 describe the inactive round. Invariants 5–8 apply to joining.

1. **No round without need.** No ballot is sent before a survey's answers meet the
   contract's conditions. At most `f` recovering members never cause one.
2. **A promise is durable before it is told.** `promised` in the hard state only grows.
3. **A holding member does nothing in its group.** `vsr_protocol_ready` is false while it
   holds, so no module sends, counts or grants anything, and no round or transfer runs. It
   makes one offer, which stays retained while it holds.
4. **A decision rests on one moment.** The leader counts an answer to its last question only
   if the answer names the hold that it knew for that member before it asked.
5. **The last normal view names the reported history.** A hint may raise `view` first.
   A live RESTORE and replay change working state, not the public history tuple. The
   tuple switches only when the installation record is safe: NORMAL for a member,
   with INSTALLED during a handoff, or nonvoting for a learner.
6. **The commitment goes back in one place.** That is a RESTORE in a transaction whose hard
   state has a view of a later restart number than its last normal view.
7. **No vote in a later number before its installation record is safe.** It must be
   readable and synchronized under either durability policy: under `VSR_REPLICATED`,
   advancing the restart number of the last normal view marks the record for flush
   (decisions/few-records-are-flushed).
8. **Votes, offers, answers and advertisements of one restart number never count in
   another.**

## How it works

### The stored state

The hard state adds `promised`, `survived`, `origin` and `partial`. Its existing
`recovery_owed` field distinguishes the reasons a member owes recovery. Each hard-state
record carries all five
(`vsr_protocol_hard`, decisions/hard-state-continues-the-last).

| Field | Meaning |
| --- | --- |
| `promised` | the last ballot promised, 0 for none |
| `survived`, `origin` | the report: what was seen at or below `survived` under a restart number from `origin` on has survived |
| `partial` | the log above the commitment hasn't been compared with the history that its base belongs to |
| `recovery_owed` | why a quorum recovery is owed: not at all, for a restart, or for a lost store |

A log offer carries `survived`, `origin` and `partial` too. A foreign RESTORE marks
any retained suffix `partial`. It keeps the old report on disk if `survived` fits at
or below the base, otherwise clears both report fields so a later truncation cannot
leave an out-of-range report. The live public `survived` does not change then. The
installation record takes the report from the selected offer and clears `partial`.
The range check at RESTORE protects the store bounds; it does not prove that the
old report describes the foreign base.

### Screening by restart number

The epoch and transition modules screen the message's number against the local view's
number after checking the cluster, before using it as epoch or view evidence. A later
hint is not an accepted vote or offer. Sender, nonce, revision and compatibility checks
still apply to the requested work. CHECKPOINT and EPOCH_STARTED count within a restart
number, regardless of its view count.

| The message's number | What happens |
| --- | --- |
| earlier than the replica's | drop except RECOVERY, GET_STATE, GET_LOG and START_EPOCH of an older epoch; answer eligible requests without counting earlier coverage or serving an earlier-number revision |
| the same | the usual epoch and view rules |
| later, same epoch, known current/previous/seed peer | fence the view and restart recovery, warm-up, or the epoch transfer already in progress |
| later, later epoch | a valid descriptor from a current or seed peer takes the later epoch path; it cannot use the old commitment to skip the fence or transfer |
| later, in an earlier epoch than the replica's | drop (docs/protocol-restart.md "What this does not cover") |

### Survey and round (inactive design)

Each member has at most one survey or one round of its own, and holds for at most one
leader. A leader holds for itself.

| Timer | Length | Then |
| --- | --- | --- |
| a recovery without a selection, or an order not yet used | `view_timeout_ns` | a survey; the first one for an order starts at once |
| a survey | each `heartbeat_ns` | the call again, to those that haven't answered |
| a survey without all its answers | `view_timeout_ns` | it ends; `VSR_WAITING_OPERATOR` is set if an order could have turned its answers into a round |
| a round | each `heartbeat_ns` | the call again, to every member, which renews their holds |
| a round's question without all its answers | `view_timeout_ns` | the round is given up |
| a hold without a call | `view_timeout_ns` | it ends |

As everywhere, a deadline is reported only while the poll would act on it
(decisions/deadline-means-work), and a replica that waits for its disk stands aside: it
makes no promise and leads nothing.

A member that is asked answers from a settled store. It waits until its STOREs are safe and
its log is stored to its end, as before any offer. A member that holds ends the round and the
transfer it was in, and drops the nonce of its recovery. When the hold ends without an
outcome, a NORMAL member is ready again, one in VIEW_CHANGE enters its view again, and a
RECOVERING one begins its recovery anew.

For the round, a settled store is not necessarily a *whole* history. From a foreign
RESTORE through the last revision before safe installation, the offer is unfinished,
including after a gap discarded the entire suffix. A higher view learned before RESTORE
does not by itself make a mix. The round needs that distinction on disk after a crash
and in the answer; today's retained-suffix `partial` bit misses the gap case. The round
can use the same bit by setting it in every foreign RESTORE and keeping it set through
suffix and replay writes until installation. An unfinished offer ends at `committed + 1`.
If all offers are unfinished, this can leave only a checkpoint even with newer entries
on disk. Restoring one's own checkpoint does not by itself warrant a whole offer:
that would need proof that the pre-RESTORE history was whole and no gap, truncation
or replacement changed it. The round does not rely on that optimization.

For eligible full offers, select the best whole by last normal view, then log end, then
lower ID; select the best unfinished by trusted end, then lower ID. A whole history wins
on equal ends. Do not fold a pairwise comparison over arrival order: the highest-view
whole copy need not be the longest whole copy. Use the same selection in the survey and
on the final answers to check leadership. For the history to install, consider eligible
witnesses too; the leader must be able to fetch and install the chosen one. A longer
unfinished prefix can predate the best whole copy's writes. The unresolved comparison
is under “Why a survivor's acknowledgment is enough” in docs/protocol-restart.md.

A whole winner takes the highest commitment of whole answers in its last normal view.
Keep the earlier report if nothing new is known committed; otherwise `origin` names
the winning history's number. If that number is older than another possible installed
history, the same-view maximum alone cannot certify the interval: see the open case
under “What clients see” in docs/protocol-restart.md. An unfinished winner installs only
its trusted prefix.
Do not take another answer's commitment, even one below its end. Carry the winner's own
prior report only if the installed entries through `survived` match in every restart
number from `origin` through the one being left; without that evidence set both fields
to zero. The base's working commitment and the cross-number report are separate.

### Joining a later number

A selected offer whose last normal view is of a later number than the replica's own marks
its target *foreign*. This holds for recovery, epoch transfer and warm-up. A foreign target
always rebuilds, and its snapshot phase chooses the base:

1. The replica's own checkpoint, if its op is at or below the selected commitment, it is
   usable in the target role, and the offer vouches for it. Equal checkpoint ops must
   close with the same entry name (epoch, view, op). For a newer donor checkpoint, look
   up its closing entry in the local retained log. For an older or absent donor checkpoint,
   fetch the local checkpoint's closing op from the donor's retained log and compare names.
2. The offer's checkpoint, fetched and synced if needed for a full replica. A witness
   restores only the anchor.
3. The empty state, if neither checkpoint is chosen.

The RESTORE of the base comes first even if it is the checkpoint the store already has,
so that the client table is also replaced. The transaction contains only RESTORE and
HARD_STATE. It resets working commitment and the stored-client frontier to the base; a
full replica INSTALLs that base, including genesis when empty. RESTORE keeps the suffix
if there is no gap after the base and marks any retained suffix partial.

`TARGET_PREFIX` probes the last op in the retained overlap. If it differs, the target bisects
to find the first difference; matching `(epoch, view, op)` proves the prefix through that op.
Each probe fetches one entry from the selected revision with a fresh nonce and matches a
cached or loaded local entry name. A newer donor anchor matched before RESTORE vouches for
entries up to that anchor, which the donor cannot resend. Ordinary chunk fetch, comparison
and append continue from the first unmatched op; entries past the donor end are truncated.
`STATE_UNAVAILABLE` for a probe or exhaustion of its retries restarts selection; a failed
adoption also restarts it. A refused SEND does not consume a retry.

The safe installation record publishes the offer's report and advances the last normal view
only after the selected log, application (if full) and client results are ready. Voting and
executed replies do not run while the public tuple is frozen. A more recent hint or descriptor
cannot interrupt a foreign installation record already in flight; it can be learned again
when that record is safe.

The stored RESTORE and a status observation have different fences. RESTORE may lower the
stored commitment while the last normal view still names the old history. Within one run,
`vsr_status` must not show a lower `committed` until it reports the later `restart`. The
host must not see the new base's commitment paired with the old history's number, even
between RESTORE and NORMAL (S3 in [the harnesses](../harnesses.md)).

### Fences that a later number relaxes

Each of them holds unchanged within one restart number. For a foreign target, or a message
of a later number, this changes:

| Fence | Where | With a later number |
| --- | --- | --- |
| the committed floor of a selection covers the replica's own commitment | `raise_floor`, `select_best`, `receive_discovery` | the floor is what the later number has said alone |
| a chunk's entry that differs at or below the commitment fails the replica | `compare_chunk`, `append_chunk` | the commitment is the base's, so none lies there |
| the working commitment never goes back | `advance_transactions`; the stores | only the base's RESTORE can lower it; public commitment and applied stay frozen with the old report until safe installation |
| a recovered boundary cannot exceed local commitment outside TRANSFERRING | `vsr_validate_recovered` | RECOVERING with `view` in a later number than `last_normal_view` may be below the boundary even in STEADY; wire offers still have to cover it |
| a checkpoint that the application has passed isn't installed; the replica's own checkpoint and log need no check | `snapshot_phase`, `keeps_history`, `application_ahead` | the application goes back to the base, and the base is vouched for first |
| a warmed learner starts past its commitment | `snapshot_phase` | it starts past the base |
| a fetch cursor past the selected end fails the replica | `snapshot_phase` | can't happen: a base past the end isn't vouched for |
| a recovery needs `q` answers and a witness needs extra full-member responses through the checkpoint | `recovery_poll`, `prefix_held` | an eligible later primary alone suffices under the stored-promise and store-loss conditions; no extra witness prefix wait |
| an offer must reach a promoted witness's old log | `offer_reaches` | prove or replace the foreign base instead, discarding the old suffix if there is a gap |
| an answer or an offer from below the last normal view or the view isn't taken | `receive_recovery_response`, `receive_discovery` | views of a later number are higher anyway; one of an earlier number is never taken |
| no recovery completes under an undecided RECONFIGURE | `proposed_boundary` | one that joined does |
| a later epoch's boundary below the commitment fails the replica; one at or below it needs no transfer | `vsr_epochs_event` | the replica goes through the fence of its old epoch and a transfer |
| an eligible settled store makes an offer | `offer_current`, fetch server | no new local offer while view and last normal view name different numbers, and no response serving an old-number revision under the later number |
| completed client state can answer a route | `routes_poll`, `route_load_complete` | pending routes get BUSY rather than an executed reply from either the old table or a staged rebuild |
| safe commitment is notified to modules in order | `advance_transactions`, `vsr_transition_notifies` | notification resets to the base and pauses until replay or room relief can use a proven prefix |
| coverage and epoch-installed promises count across view changes | `coverage_ready`, `vsr_checkpoint_event`, `vsr_epochs_event` | reset on number changes; checkpoint coverage is neither advertised nor counted while awaiting the later history |
| PUBLISH of an older checkpoint is corrupt | H5, the memory oracle | unchanged: going back is a RESTORE |

Both stores accept a RESTORE below the beginning of the log. When the log does not
continue the new base, the RESTORE discards it. See [Indexed storage](../../vsr-api.md#indexed-storage).

[The harness oracles](../harnesses.md) track the staged history from RESTORE and
compare reported histories within one restart number and across a restart through
the survived position. S3 does not permit a decrease in public commitment under
the same number in a live incarnation.

### Restart during installation

Before a RESTORE reaches the recovered prefix, there is no new base on disk. A prefix
that includes RESTORE or any following suffix or replay writes, but not the installation
record, still names the old last normal number. It is unfinished for the planned round
whether or not any entries follow its anchor. Boot retains the recovered anchor without
starting the core's local INSTALL for it; it reselects an eligible later offer before using
that history. If the installation record survives, boot sees the later history and its
report and follows the ordinary boot rules. The live status projection is not persisted.

### Replicated handoff and restart

Under `VSR_REPLICATED`, the safe prefix stops before a marked boundary or
INSTALLED record until it is durable ([log.md](log.md) "Hard state"). An
intact store therefore scopes restart debt to the epoch it records, and
only creates it for a current member in INSTALLED or STEADY. Lost-store
recovery debt is separate and persists when the epoch changes
([recovery.md](recovery.md) "Boot restore"). A recovering INSTALLED replica
can offer its boundary for epoch installation, without endorsing its
pre-crash view or tail ([transfer.md](transfer.md) "Offers and the fetch server").

## Edges

- [recovery.md](recovery.md) has the ordinary recovery, whose round joins a later number too,
  and [transfer.md](transfer.md) the phases of a target.
- [epochs.md](epochs.md) has the handoff.
- [checkpoint.md](checkpoint.md) issues the RESTORE and the INSTALL.
- [reads.md](reads.md) answers a read for a position that may be gone.
- [../io/codec.md](../io/codec.md) and [../io/store-format.md](../io/store-format.md) have the
  wire and stored forms.

## Failure handling

A refused STORE or SEND leaves the installation step undone for a later poll.

In the inactive round, calls repeat to cover a lost call or answer. A leader
whose checkpoint FETCH fails for good gives up after `view_timeout_ns`
without progress. The next round uses a higher number; exhaustion latches
`VSR_FAILURE_EXHAUSTED`.

## Tests that prove it

`tests/unit/codec.c` pins the restart message layouts; `tests/unit/validate.c` checks
messages, orders and hard state. `tests/unit/memory.c` checks stored restart fields and
`tests/unit/store.c` recovers them from disk. `epoch_restart_number` in
`tests/integration/epochs.c` checks epoch entry and refusal of a later descriptor from
an earlier number.

`tests/integration/restart_join.c` seeds a later NORMAL history without running a restart
round. It exercises intact and missing stores, promise and quorum conditions, a live view
change, a witness, a learner, same/lower-boundary epoch transfers, an undecided RECONFIGURE,
and stale traffic including checkpoint and epoch promises. It checks convergence and that
an old executed result does not survive in the rebuilt history. The witness, learner,
cross-epoch transfer and same-epoch rollback below a boundary each restart after RESTORE.

`tests/regression/restart_join_base.c` covers equal, older, newer and unproved anchors,
a donor image and an empty base. It checks the RESTORE, retained suffix and lost client
records against seeded histories, samples the public tuple throughout installation, and
repeats the first schedule, crashing for each join STORE in turn: before the STORE,
with the readable STORE kept but before SYNC, and after SYNC. A refused checkpoint proof
must retry selection and then keep the vouched-for image. These tests exercise
joining under `VSR_DURABLE`, not whole-group outages, replicated-mode flushes,
or the survey and restart round.

- `full_group_outage` cuts power at successive handoff steps and checks the
  disk prefixes at announcement and vote. Its witness case also cuts around
  the full primary's boundary flush and both final old-view message forms,
  then retrieves that primary's checkpoint image after reboot.
- `learner_settles` distinguishes an intact replicated learner's restart
  from a restart that finds a recorded lost-store debt.

`tests/unit/protocol.c` issues the four kinds of hard record directly and
checks their STORE and SYNC frontiers. None of these tests needs the
whole-group restart round.

`tests/unit/memory_cluster.c` and `tests/integration/restart.c` boot separate histories.
They check that the harnesses accept a changed tail but still reject disagreement within a
number or across a reported shared prefix. They do not prove that the round chose the best
history or reported the greatest valid survived position.

The round needs scripted checks of both selection and reporting. In three members let
L and S hold an answered X in view 0. Cut S off, take L and P to view 1 with X, then
restart those two. L wins; P restores below X but does not finish joining. Lose L's
store and name L gone. The next round must keep X from S, including when P's RESTORE
discarded a suffix on a gap. Separately, when a longer unfinished offer can win, put
different writes at the same op on the two histories. Check the installed write, the
zero report in the absence of identity evidence, and `VSR_REPLY_RESTARTED` for a causal
read of the lost write. These are round tests, not coverage supplied by the join fixtures.

## Known limits

Those of docs/protocol-restart.md "What this does not cover".
