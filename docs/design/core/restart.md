# Restart of a whole group

Covers: nothing; [transition.md](transition.md) covers the module that installs histories and links this doc.
Contract: `include/vsr.h`; docs/protocol-restart.md
Tests: see “Tests that prove it” for the distinction between format checks and protocol tests.

## Purpose

"Handoff and restart" below describes the implemented handoff rules. The
survey, round, and joining a later restart number are still the design in
[Restart of a whole group](../../protocol-restart.md), not current behavior.

## Invariants

1. **No round without need.** No ballot is sent before a survey's answers meet the
   contract's conditions. At most `f` recovering members never cause one.
2. **A promise is durable before it is told.** `promised` in the hard state only grows.
3. **A holding member does nothing in its group.** `vsr_protocol_ready` is false while it
   holds, so no module sends, counts or grants anything, and no round or transfer runs. It
   makes one offer, which stays retained while it holds.
4. **A decision rests on one moment.** The leader counts an answer to its last question only
   if the answer names the hold that it knew for that member before it asked.
5. **The last normal view names the history.** Its restart number is that of the history
   that the replica holds, also while its view is already of a later one. Only the NORMAL
   record at the end of an installation raises it.
6. **The commitment goes back in one place.** That is a RESTORE in a transaction whose hard
   state has a view of a later restart number than its last normal view.
7. **No vote in a number before its NORMAL record is durable** (decisions/few-records-are-flushed).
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

A log offer carries `survived`, `origin` and `partial` too. Carrying these fields does
not install a history. The installation described under “Joining a later number” must
take the report from the offer, set `partial` with a RESTORE that leaves entries above
its base, and clear it with the NORMAL record.

A restart in which nothing was known to be committed since the last one, so that the
survived position is the old one, keeps the old `origin`. Otherwise `origin` is the restart
number of the winner's last normal view.

### Screening by restart number

This comes after the check of the cluster and before every other one, in the epoch module
and in the transition module alike. A checkpoint's advertisement, which is taken in any view
of an epoch, is screened too, and coverage starts over with each number.

| The message's number | What happens |
| --- | --- |
| earlier than the replica's | dropped, but for a RECOVERY, a fetch, a RESTART_CALL, and what an older epoch is answered with NEW_EPOCH for |
| the same | the rules of epoch and view, as always |
| later, from a member of either group or of the seed | the replica joins: a member becomes RECOVERING, a learner asks for a history of that number, a later epoch's descriptor is taken as always |
| later, in an earlier epoch than the replica's | dropped (docs/protocol-restart.md "What this does not cover") |

### Survey and round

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

The leader selects its own offer, as the primary of a view does, or a witness's, from which
it fetches what its own log lacks. The target rebuilds the application if the leader was
recovering. A witness's history that can't be installed is passed over for the leader's own,
without another question.

### Joining a later number

A selected offer whose last normal view is of a later restart number than the replica's own
marks its target as *foreign*. This holds for each goal: a recovery, an epoch transfer, a
warm-up. A foreign target always rebuilds, and its snapshot phase chooses the base:

1. The replica's own checkpoint, if the offer vouches for it. With the offer's checkpoint at
   or past the replica's own one, the replica's log must hold the entry that the offer's
   closes with. With an older one or none, the offer's log must hold the entry that the
   replica's closes with, which takes a fetch of that one entry.
2. The offer's checkpoint, fetched if it isn't held.
3. None, when the offer has none.

The RESTORE of the base comes first even if it is the checkpoint that the store already has,
since it also replaces the client table. With it the replica's commitment, what it knows as
applied, the stored clients and the floor of the selection become the base's. Fetch, compare,
append, replay and normal then run as for any target. A RESTORE that leaves entries above its
base marks them partial.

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
| the commitment never goes back | `advance_transactions`; the stores | it does with the base's RESTORE |
| a checkpoint that the application has passed isn't installed; the replica's own checkpoint and log need no check | `snapshot_phase`, `keeps_history`, `application_ahead` | the application goes back to the base, and the base is vouched for first |
| a warmed learner starts past its commitment | `snapshot_phase` | it starts past the base |
| a fetch cursor past the selected end fails the replica | `snapshot_phase` | can't happen: a base past the end isn't vouched for |
| a recovery needs `q` answers | `recovery_poll` | the primary's alone, under the contract's conditions |
| an answer or an offer from below the last normal view or the view isn't taken | `receive_recovery_response`, `receive_discovery` | views of a later number are higher anyway; one of an earlier number is never taken |
| no recovery completes under an undecided RECONFIGURE | `proposed_boundary` | one that joined does |
| a later epoch's boundary below the commitment fails the replica; one at or below it needs no transfer | `vsr_epochs_event` | the replica goes through the fence of its old epoch and a transfer |
| a promise of coverage, or of having installed an epoch, counts for good | `vsr_checkpoint_event`, `vsr_epochs_event` | counts only in its number |
| PUBLISH of an older checkpoint is corrupt | H5, the memory oracle | unchanged: going back is a RESTORE |

Both stores accept a RESTORE below the beginning of the log. When the log does not
continue the new base, the RESTORE discards it. See [Indexed storage](../../vsr-api.md#indexed-storage).

The oracles in `docs/design/harnesses.md` (H5, H9, H10, S3, W2 and W3)
compare histories within one restart number and across a restart through
the survived position.

### Handoff and restart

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

- A lost call or answer is covered by the call's repetition.
- A refused STORE or SEND leaves the step undone, and the next poll tries it again.
- A leader whose installation fails for good, such as by its own FETCH of a checkpoint it
  lacks, gives up after `view_timeout_ns` without progress, like the primary of a view. The
  next round uses a higher number.
- No restart number left: `VSR_FAILURE_EXHAUSTED`.

## Tests that prove it

`tests/unit/codec.c` pins the restart message layouts; `tests/unit/validate.c` checks
messages, orders and hard state. `tests/unit/memory.c` checks stored restart fields and
`tests/unit/store.c` recovers them from disk. `epoch_restart_number` in
`tests/integration/epochs.c` checks epoch entry with a restart number in the descriptor's
message. These tests establish what can be stored and exchanged. They do not exercise a
round, installation of a later number or recovery of a whole group.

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

## Known limits

Those of docs/protocol-restart.md "What this does not cover".
