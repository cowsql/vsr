# Epochs

Covers: `src/epochs.c`, `src/epochs.h`
Contract: `include/vsr.h`; docs/design/model.md "Membership and state availability"; docs/protocol.md "Authority and quorums", "Epoch handoff and witnesses"; docs/vsr-api.md "Initialization", "Requests, replies, and reads", "Log and checkpoint transfer"
Tests: `tests/unit/inline_members.c`, `tests/integration/epochs.c`, `tests/regression/boundary_from_view_change.c`, `tests/regression/donor_changes_view.c`, `tests/regression/epoch_announcement_recovery.c`, `tests/regression/next_epoch_before_steady.c`, `tests/regression/stranded_handoff.c`, `tests/regression/skipped_removal.c`, `tests/regression/fence_before_normal.c`, `tests/regression/hard_state_continues.c`, `tests/regression/review_epoch_recovery_vote.c`, `tests/regression/recovery_into_handoff.c`, `tests/regression/recovery_before_boundary.c`, `tests/regression/admitted_recovery.c`, `tests/regression/seeded_recovery.c`, `tests/regression/demoted_before_installed.c`, `tests/regression/full_group_outage.c`, `tests/regression/learner_follows.c`, `tests/regression/learner_restart.c`, `tests/regression/dead_backup_apply.c`, `tests/regression/check_epoch_in_handoff.c`, `tests/fuzzy/cluster.c`

## Purpose

The epochs module carries a replica from one epoch into the next. It
enters a new epoch once that epoch's boundary is known to be committed. It
then drives the local phase from `TRANSFERRING` through `INSTALLED` to
`STEADY` (`enum vsr_epoch_phase` in [`include/vsr.h`](../../../include/vsr.h)).
Along the way it exchanges START_EPOCH and EPOCH_STARTED messages, keeps
checkpoint drops fenced, and retires or returns to warm-up a replica that
the new membership leaves out. It also answers two questions for the rest
of the core: may this committed entry be applied yet, and is the handoff
into a given epoch complete (`CHECK_EPOCH`).

The rules it implements are the public contract's:
[docs/protocol.md "Epoch handoff and witnesses"](../../protocol.md#epoch-handoff-and-witnesses)
and [model.md "Membership and state availability"](../model.md#membership-and-state-availability).
This document describes how `src/epochs.c` carries them out. It does not
restate them.

The module moves no history itself. Fetching state from a donor and quorum
recovery belong to the transition module ([transition.md](transition.md)).
The epochs module decides when to start them and when their result counts as
installed.

## Invariants

1. **A replica enters an epoch only through a committed boundary.** There
   are two ways in. The replica's own commit notification of a RECONFIGURE
   entry in its current epoch (`vsr_epochs_committed`) is one. The other is
   a START_EPOCH or NEW_EPOCH descriptor for a later epoch, sent by a peer
   in the receiver's current membership or in its seed, and naming a
   previous membership. Descriptors from self, from a wrong cluster, or
   from any other sender are consumed and ignored. A descriptor for exactly
   the next epoch must also name the receiver's current membership as its
   previous one. A replica that the descriptor leaves out takes the epoch into
   its record only, and retires (invariant 12).
2. **Entering an epoch abandons the old epoch first.** `begin` sets the
   state to `TRANSITIONING` and resets the view counts to zero. The local view
   takes the greater of its own restart number and the descriptor message's;
   the last normal view keeps its own number. This ends
   every old-epoch transition round (`vsr_transition_epoch_entered`) before
   it installs the new configuration with phase `TRANSFERRING`.
3. **A replica that lacks the boundary fences the old epoch before it adopts
   the new descriptor.** When the boundary is ahead of the local stable
   commit, the log is not stored through it, or the descriptor is for a later
   restart history, it waits in the
   `EPOCH_NEW_FENCE` stage. It is adopted only once
   `vsr_transition_epoch_fence` reports the fence safe, or within the same
   restart number once the boundary is committed locally after all. At most one descriptor waits at a time.
   While one does, the replica doesn't enter `NORMAL`: `vsr_protocol_normal`
   leaves the state alone when `vsr_epochs_waiting` holds, so a round that
   was already running ends without a `NORMAL` member of the old epoch.
4. **Phase changes are safe before they take effect.** `INSTALLED` and
   `STEADY` are each written as a hard state first (`persist_phase`). The
   in-memory phase changes only once that transaction is safe under the
   durability policy (`safe_sequence >= sequence`). Every hard state built
   until then says the new phase and what came with it, so within an epoch the
   stored phase never goes back
   ([decisions/hard-state-continues-the-last](../decisions/hard-state-continues-the-last.md)).
   `RETIRED` takes effect the same way, also where no phase changes (`leave`).
5. **`INSTALLED` requires local installation** (`locally_installed`). The
   configuration must be durable (`stable_configuration`: no hard state
   pending, the last hard state safe, and the log committed and stored
   through the boundary). No transition round may be active. A member that
   the new membership makes full must already hold the full role. A replica
   whose own role (`status.role`) is full, whether the new membership keeps,
   demotes or omits it, must have applied through the boundary and stored
   completed-client state through it, with no results pending. A witness has
   no application to wait for, even if the previous membership made it full.
6. **Only an installed current member promises.** EPOCH_STARTED is sent
   only for the replica's current epoch. The replica must be installed and
   a member of the current group, and its configuration durable. Even
   under `VSR_REPLICATED`, its INSTALLED record must have passed a SYNC before
   it can promise or vote (decisions/few-records-are-flushed). A learner or a
   removed donor never sends EPOCH_STARTED.
7. **`STEADY` requires the promise quorum or a later boundary.** The quorum
   is distinct EPOCH_STARTED promises from at least `count - faults`
   current members, at least `faults + 1` of them full, in the same restart
   number. A member counts its own promise. Learning a later number clears
   the counted promises and pending announcements. The other way in, for a removed donor, is committing the
   next epoch's RECONFIGURE entry in this epoch (`successor`). A member or
   learner that commits it leaves this epoch for the next one instead
   (decisions/next-boundary-proves-handoff). A peer's phase never counts.
8. **Checkpoint drops stay fenced for the whole handoff.** From the moment
   a handoff is armed, or a later descriptor starts waiting for its fence,
   the module holds `vsr_checkpoint_guard(v, true)`. It releases the guard
   when `STEADY` takes effect.
9. **Application stops at the boundary for a replica that must not apply
   past it.** That is a witness of the new group, or a replica that was full
   in the old group and is not full in the new one. Such a replica applies
   no entry past the boundary. A `CHECK_EPOCH` entry is applied only once
   `vsr_epochs_ready` holds for its target. A transfer or a restart inside a
   handoff doesn't wait for it: it ends at the boundary
   ([transfer.md](transfer.md) "State transfer").
10. **`STEADY` settles the replica's role.** A replica absent from the new
    membership retires (`RETIRED`, persisted as `VSR_HARD_RETIRED`), unless
    it is a learner. A learner returns to `WARMING`, persisted as
    `VSR_HARD_RECOVERING` (decisions/learner-collects-promises). A member
    takes its role from the new membership. Its applied position resets to
    0 when that role is witness.
11. **A member that owes recovery follows the recovery path when the new group
    tolerates a fault.** The `EPOCH_FENCE` stage asks
    `vsr_transition_epoch_recover` before it considers a single-donor
    transfer. That call starts the recovery only for a replica that owes
    one, is a member of the current group, and whose group has
    `faults > 0`. That path needs a quorum unless the later primary alone
    qualifies ([restart.md](restart.md) “Joining a later number”). A learner that restarted without its state owes one until
    it settles it (decisions/learner-settles-its-debt), so this holds when a later
    group admits it before. Epoch entry clears the debt of an intact-store
    restart, which cannot have forgotten an installation in the new epoch.
    A learner, a removed donor, or a member of a group with `faults == 0`
    takes the single-donor transfer instead, and retains any lost-store debt. A member that started
    without a store in the epoch that its seed names has its recovery running
    before this module is armed and never reaches `EPOCH_FENCE`, so with
    `faults == 0` it stays `RECOVERING`
    (open/faultless-primary-reuses-op).
12. **A member that a later epoch leaves out retires at once**
    ([decisions/left-out-member-retires](../decisions/left-out-member-retires.md)).
    It is left out when its own configuration names it, in the current group or
    in the previous one, and neither group of the descriptor does (`left_out`).
    It ends its old epoch as invariant 3 says, whether or not it holds the
    boundary, and copies none of the later epoch's history. A learner is never
    left out. A member that the descriptor's previous group names hands over
    first.

## How it works

### State and memory

`struct vsr_epochs` lives in the extension arena. `vsr_epochs_size` asks
for the struct alone, aligned to `max_align_t`: its arrays are inline, each
of `VSR_MAX_MEMBERS` entries, so the size depends on no option and the call
cannot fail.

- `pending_members` and `pending_previous_members` back the copy of one
  waiting descriptor (`pending_epoch`, `pending_current`,
  `pending_previous`).
- `started` holds one byte per current member, set when that member's
  promise arrives.

The core zeroes the arena, so a new instance starts in `EPOCH_IDLE` with no
promises. `init` sets `retry_at` to `VSR_NO_DEADLINE`.

The other fields:

| Field | Meaning |
| --- | --- |
| `stage` | Where the local handoff is (below) |
| `epoch` | The epoch the promise state belongs to |
| `pending`, `pending_peer`, `pending_view` | The descriptor waiting for its fence, its sender and the announcement's view |
| `peer` | The donor for a single-donor transfer |
| `sequence` | The store transaction of the last `persist_phase` |
| `issued`, `record` | That transaction's phase isn't in memory yet, and the epoch with that phase |
| `retry_at` | When announcement rounds restart |
| `cursor`, `announce`, `promise` | The position and kind of the current send round |
| `learner` | One learner owed a unicast promise |
| `installed` | This replica has installed the current epoch |
| `transferring` | A transfer or recovery was started for this handoff |
| `guard` | The checkpoint guard is held |
| `successor` | The next epoch's boundary committed here (invariant 7) |
| `sends` | Sends in flight; counted on emit and completion but used for no decision |

### Stages

`stage` (`enum epoch_stage`) orders the local work. `vsr_epochs_poll` takes
at most one step per call. A stage that takes no step falls through to the
send round, except `EPOCH_NEW_FENCE` and `EPOCH_LEAVE`, which return:

| Stage | Waits for | Then |
| --- | --- | --- |
| `EPOCH_IDLE` | Nothing to do, or a learner ready to install | Answers promises; `learner_installs` |
| `EPOCH_NEW_FENCE` | The old epoch's fence to be safe, or the boundary committed | `begin` with the waiting descriptor, or `leave` when it leaves the replica out |
| `EPOCH_FENCE` | A started quorum recovery or transfer, or a durable configuration | `EPOCH_CATCHUP` |
| `EPOCH_CATCHUP` | `locally_installed` | `persist_phase(v, false)` |
| `EPOCH_INSTALL_WAIT` | The `INSTALLED` hard state to be safe | Phase `INSTALLED`, `EPOCH_INSTALLED` |
| `EPOCH_INSTALLED` | The promise quorum, or `successor`, a durable configuration, and no adoption of a checkpoint under way | `persist_phase(v, true)` |
| `EPOCH_STEADY_WAIT` | The `STEADY` hard state to be safe | Phase `STEADY`, `EPOCH_IDLE` |
| `EPOCH_LEAVE` | The `RETIRED` hard state to be safe | State `RETIRED`, `EPOCH_IDLE` |

`arm` starts a handoff in the current epoch. It clears `started`, records
the epoch, and picks the default donor. It clears `issued`, `installed`,
`transferring`, `successor`, `promise` and the learner slot, and starts an
announcement round. It sets `EPOCH_FENCE`, schedules the first retry, drops
any waiting descriptor, and takes the checkpoint guard. `donor` picks the
first full member other than self, from the previous group first and then
from the current group, and returns 0 when there is none.

### Entering an epoch

**From a commit notification.** The replication module calls
`vsr_epochs_committed` for each entry as `notified_commit` advances. It
skips, without a notification, a prefix that a published checkpoint already
covers, so a boundary inside that prefix never reaches this module as a
commit. `notified_commit` starts at 0 in a new instance, so after a restart
the committed entries still in the log are notified again. Only a
RECONFIGURE entry of the current epoch matters. Its membership must name
epoch `current + 1`, or the module latches `VSR_FAILURE_INVARIANT`. When
the current phase is not yet `STEADY`, the committed boundary is the
`successor` evidence (decisions/next-boundary-proves-handoff):

- A removed donor (outside the new group and not a learner) sets
  `successor` and stays in its epoch, to retire there.
- A member of the current group takes its role in the current membership
  at once, as `STEADY` would have given it, and a witness resets its
  applied position. A learner keeps its role. Either then enters the next
  epoch.

In every case but the removed donor's, the current membership is copied
into `previous`, and `begin` runs with the entry's membership as current
and the entry's op as the boundary.

**From a message.** `vsr_epochs_event` consumes every START_EPOCH, NEW_EPOCH
and EPOCH_STARTED message, so no other module sees them. It screens by
restart number first: an earlier-number message can only ask for a redirect
by START_EPOCH for an earlier epoch. A later number from an earlier epoch
is ignored. An eligible START_EPOCH for an earlier epoch is answered with
NEW_EPOCH, whoever sent it
(`vsr_transition_redirect`): the sender waits for promises or history that the
members of its epoch no longer give. Any other descriptor for an earlier epoch
is ignored. A matching descriptor for the current epoch requests promises
in the same number; in a later number it supplies a restart hint instead.
A later-number EPOCH_STARTED at the known boundary is likewise a hint, not
a counted promise. A descriptor for a later epoch is checked against invariant 1:

- Within one restart number, its boundary below the local stable commit
  latches `VSR_FAILURE_INVARIANT`. A descriptor of a later number is not
  compared to the old commitment and always goes through the old-epoch fence.
- In the same number, when the boundary is already committed and stored
  locally and the descriptor doesn't leave the replica out, `begin` runs at
  once, preferring the sender as donor.
- Otherwise the descriptor and its members are copied into the pending
  slot, the state becomes `RECOVERING`, the guard is taken, and the stage
  becomes `EPOCH_NEW_FENCE`, whatever stage the module was in. While a
  descriptor waits, a further one whose boundary is ahead is dropped. Peers
  keep announcing and redirecting, so it is learned again. A further one
  whose boundary is committed and stored locally still runs `begin` at
  once, and `arm` drops the waiting one.

A transition round can have its `NORMAL` record in the store when the
descriptor arrives. The fence waits for that record and is stored after it.
The round then ends, but the state stays as it is (invariant 3). No `NORMAL`
record follows the fence's: no round issues its own while a descriptor waits.
Entering the epoch resets what the round left.

A PREPARE, COMMIT or START_VIEW of the old epoch that arrives while the fence
is outstanding can still start a round and have VIEW_CHANGE stored after the
fence. That round sends nothing: it waits for the same stores.

The `EPOCH_NEW_FENCE` stage calls `vsr_transition_epoch_fence` while the
boundary is still ahead of the stable commit or belongs to a later history. That call sets the state to
`RECOVERING`. Once no store transaction, application batch or result is
outstanding, it records the old configuration as a `RECOVERING` hard state
with the stable commit as its commit, and reports when that record is safe.
A phase record of the old epoch that this module hasn't taken up by then never
is: the stage has moved on. The fence still says its phase, the role that
`STEADY` settled, and a removed donor's `RETIRED`. The next epoch ends them and
starts its own phases.
A hinted replica that has stored nothing needs no fence, and the call
reports at once. `begin` runs with the waiting descriptor once the fence is
safe or, within the same number, the boundary has become committed; entering
the epoch consumes the fence, so a later handoff records its own. For a descriptor that leaves the
replica out, `leave` runs instead.

**`begin`** sets `TRANSITIONING` and starts the view at `VSR_VIEW_FIRST(number)`,
where `number` is the larger of the local view's restart number and the one
in the announcement (the local view supplies both for a locally committed
boundary). It resets the last normal view's low bits without changing its
restart number and calls `vsr_transition_epoch_entered`. It installs the
configuration through `vsr_protocol_configuration` with phase
`TRANSFERRING` and calls `arm`
(`enter`). Then it sets the protocol's `replay` flag if the replica is full
and not joining a later history. A sender that is full in either group
replaces the default donor.
When the boundary is already committed and stored, `begin` marks the hard state
dirty, so the replication module persists the new configuration. Otherwise the
transfer or quorum recovery that `EPOCH_FENCE` starts marks it dirty, and
clears `replay` again. Commitment can be learned in any state, including
`VIEW_CHANGE`, so `begin` needs no state check.

**`leave`** enters the epoch like `begin`, with `replay` off, and starts no
transfer. It marks the hard state dirty, and the identity too when nothing was
ever stored, so the replication module writes the record. While the stage is
`EPOCH_LEAVE`, `vsr_epochs_issued` makes every hard state say
`VSR_HARD_RETIRED`, with the learned descriptor in phase `TRANSFERRING` and the
replica's own commitment, which may lie below the boundary. The module takes no
epoch message then: the configuration in memory no longer says that the replica
was a member, and a still later epoch would pass it for a learner. No timer
runs. Once the record is safe, the state is `RETIRED`.

### Local installation

`EPOCH_FENCE` chooses how the boundary's history arrives:

1. If `vsr_transition_epoch_recover` starts a quorum recovery in this
   epoch, the stage moves to `EPOCH_CATCHUP` (invariant 11).
2. If the view names a later restart number than the last normal view,
   history through the boundary is missing, or the new group makes this
   replica full while it does not hold the full role yet, the module starts
   a single-donor transfer from `peer` through `vsr_transition_epoch`. It
   starts one once per handoff and only when a donor exists, and moves to
   `EPOCH_CATCHUP`. With no donor the stage stays in `EPOCH_FENCE`. The
   transfer itself is the transition module's. It takes the history of any
   donor, also of one that is changing view, and ends in that donor's last
   normal view, or in the epoch's initial view with the replica's own history
   once that is enough
   ([decisions/handoff-takes-any-donors-history](../decisions/handoff-takes-any-donors-history.md)).
3. If the history is present, the stage moves to `EPOCH_CATCHUP` once the
   configuration is durable.

`EPOCH_CATCHUP` waits for `locally_installed` (invariant 5), then writes the
`INSTALLED` hard state. `persist_phase` sets `issued`, with the new phase in
`record`, and lets `vsr_protocol_hard` build the record, which asks
`vsr_epochs_issued` what the phase brings. A member records `VSR_HARD_NORMAL`
with its last normal view equal to its view. For an ordinary handoff
memory takes that view at once, since an offer waits until the record is safe.
For a later-number history, the transfer passes the selected report to the
epoch module. The INSTALLED record advances `last_normal_view`, takes that
report and clears `partial`; the new history becomes public only when this
record is safe. `persist_phase` refuses while a
store transaction is outstanding or the hard state is dirty, and the poll
retries it.

Every other hard state built while `issued` is set says the same. A waiting
descriptor ends the `NORMAL` of it, since the old epoch is over, and a later
epoch ends all of it (`arm`).

When the `INSTALLED` record is safe, the phase becomes `INSTALLED`.
`installed` and `announce` are set, and a member also sets `promise`. A
member records its own promise in `started`, clears `replay` and enters
`NORMAL` through `vsr_protocol_normal`. It can now vote in the new epoch. A
learner or a removed donor stays `TRANSITIONING`.

### Announcements and promises

On entry from a committed RECONFIGURE, the NORMAL old primary saves the old
view and the old peers' prepared positions and outstanding SEND flags. The
first new-epoch hard record includes the boundary as committed. Once it is
safe, `send_final_commits` issues a COMMIT or a cached PREPARE in the old
envelope to each old peer. It does not reload the log for this notice. A
peer with an outstanding SEND is skipped once `final_at` (`retry_ns` from the
start of the wait) passes; a missing operation slot alone cannot skip a peer.
The deadline counts when all remaining peers have such outstanding SENDs.
Boundary application and local installation wait for this best-effort pass,
not for completion of its sends. The pass is not replayed after boot; the
recovered full donor announces the new epoch normally
(decisions/boundary-final-commit).

`send_announcements` sends nothing until `stable_configuration` holds and
its view and last normal view name the same restart number. Even under
`VSR_REPLICATED`, the safe prefix cannot reach the first record of this
epoch with its boundary committed until SYNC covers that record. The same
storage fence applies to NEW_EPOCH redirects. An announcement's recipient
can thus rely on the sender's intact disk to name the boundary again after
a crash (decisions/few-records-are-flushed). The function
sends one message per call, walking `cursor` over the current members and
then the previous members, skipping self. A peer in both groups gets each
message twice. A round has one of two kinds:

- With `announce` set, each peer gets START_EPOCH carrying `p->epoch`.
- Otherwise, with `promise` set, each peer gets EPOCH_STARTED with no body.

Every message carries the current epoch, the replica's view, and the
boundary as its number. When a round ends, its flag clears; an
announcement round is followed by the promise round if `promise` is set.

Rounds restart in five cases:

- on `arm`;
- when `INSTALLED` takes effect, and when `vsr_epochs_normal` moves an
  installed replica to `EPOCH_INSTALLED` (below);
- on a TIME event once `retry_at` passes or when none is set, in any stage
  but `EPOCH_IDLE` and `EPOCH_LEAVE`, with the next retry `retry_ns` later;
- on a failed send completion in any stage but `EPOCH_IDLE`.

A restart sets `announce` and resets the walk. It also sets `promise` when
the replica is an installed member; `arm` clears it.
`vsr_epochs_deadline` reports `retry_at` in those same stages, so
only while a TIME would restart the round (decisions/deadline-means-work).
`arm` and each TIME restart set it, and `STEADY` and `vsr_epochs_stop`
clear it.

A START_EPOCH or NEW_EPOCH for the current epoch, with the same membership
and boundary, asks for promises. If the replica has promised, two answers
are possible:

- A sender in either group sets `promise`, so a promise round sends
  EPOCH_STARTED to both groups. It does not reset the walk: a promise round
  already under way continues from its cursor, and a sender it has passed
  is answered when it asks again.
- A sender in neither group is an authenticated learner. It is recorded in
  the single `learner` slot and answered by unicast before any other send
  (decisions/learner-collects-promises). A second learner that asks before
  the first is answered overwrites the slot; the first retransmits
  START_EPOCH and is answered later.

These answers also come from `EPOCH_IDLE`, so a `STEADY` member keeps
answering peers that lost its earlier promise.

An EPOCH_STARTED for the current epoch and boundary marks its sender in
`started` once the promise state belongs to the current epoch, in any
stage, before this replica has installed too. Only current members in the
same restart number count; the view count does not matter. A later number
can be a hint to recover, but its promise does not count.

### Reaching `STEADY`

In `EPOCH_INSTALLED`, once `quorum_ready` holds or `successor` is set, and
the configuration is durable, `persist_phase(v, true)` writes the `STEADY`
hard state. It waits while the checkpoint module adopts a checkpoint
(`vsr_checkpoint_adopting`): an adoption leaves the replica in the role it began
with, in its RESTORE record and in memory, and would undo the role that `STEADY`
settles. Nor does one begin while a `STEADY` record isn't taken up
(`vsr_epochs_settling`). The record says:

- A replica outside the new group records `VSR_HARD_RECOVERING` if it is a
  learner and `VSR_HARD_RETIRED` otherwise.
- A member records its role in the new membership.

When that record is safe, the phase becomes `STEADY`. The status follows
invariant 10, and `replay` clears. The stage returns to `EPOCH_IDLE`, the
retry deadline is cleared, and the checkpoint guard is released.

### Learners

A learner is a replica outside the current group that has no role in the
previous group either (`learner`). It warms up without a vote, a retention
obligation, or a donor role. It enters a later epoch by either path above.
It installs and collects promises like a member, and at `STEADY` returns to
`WARMING`. If the group moves on before the promises arrive, its START_EPOCH is
answered with NEW_EPOCH and it follows into that epoch.

A replica that was admitted and removed while it was away knows no
configuration that names it. It can't tell that it was a member, so it goes on
as a learner.

A learner whose warm-up discovered its epoch records it as `TRANSFERRING`
through the transition module, not through this one, so the module sits in
`EPOCH_IDLE`. `learner_installs` notices it once it is `WARMING` and the
configuration is durable, with no transition round active. It moves the
learner to `TRANSITIONING` and calls `arm`. A learner that restarts in
that phase is armed by `vsr_epochs_recovered` instead (below).

### A member without a store

A replica that starts with RECOVER, no store and a seed past epoch 0 discovers
its epoch through the transition module too, which records it as
`TRANSFERRING` ([transfer.md](transfer.md) "Discovery, catch-up and warming").
If that epoch names the replica, the transition module starts its quorum
recovery and calls `vsr_epochs_discovered`. That calls `arm` and goes straight to
`EPOCH_CATCHUP`: `EPOCH_FENCE` would only choose how the history arrives, and
the recovery runs already. When it ends, the member installs like any other.

### Restart

A new instance starts from a zeroed module. `vsr_epochs_recovered` runs
after the transition module has loaded the recovered state. In epoch 0, in
a `STEADY` epoch, or when the replica is `RETIRED`, it does nothing. In any
other phase it calls `arm`. A recovered `INSTALLED` phase goes to
`EPOCH_CATCHUP` with no transfer: it only waits to be locally installed again,
then writes `INSTALLED` again.

Promises, `successor`, the learner slot and a waiting descriptor are not
persisted. Promises are collected again. Commit notification replays the
committed entries still in the log, so a next-epoch RECONFIGURE among them
sets `successor` again for a removed donor.

`vsr_epochs_normal` runs each time the replica enters `NORMAL`, so never
while a descriptor waits for its fence (invariant 3). It does nothing in
epoch 0. In a `STEADY` epoch it puts the module in `EPOCH_IDLE` and marks a
member as installed in this epoch, so a restarted `STEADY` member answers
START_EPOCH again. Otherwise:

- It arms a handoff the module has not armed for this epoch.
- When the phase is `INSTALLED` and the replica is locally installed, it
  goes straight to `EPOCH_INSTALLED`, records its own promise as a member,
  and restarts the rounds.

### Gates for the rest of the core

`vsr_epochs_apply_allowed` gates each committed entry before it is applied
(invariant 9).

`vsr_epochs_ready(target)` is true when the target is 0 or an earlier epoch.
For the current epoch, the phase must be `STEADY` and the configuration
durable. For a later epoch it is false.

## Edges

**Overview** ([overview.md](overview.md)). `src/extension.c` owns the
module's arena slot, after transition, checkpoint and reads. It dispatches
events to epochs before any other extension module. It polls epochs first.
It routes completions with tags from `VSR_TAG_EPOCH_FIRST` (768) up to
`VSR_TAG_READ_FIRST` here; the module uses one tag, `EPOCH_SEND`. It takes
the earliest of the modules' deadlines. It stops epochs first. A message
that arrives while the replica is `STARTING` never reaches the module. On
boot it calls `vsr_epochs_recovered` right after
`vsr_transition_boot_loaded`.

**Replication** ([replication.md](replication.md)). `src/protocol.c`:

- calls `vsr_epochs_committed`, through `vsr_extension_committed`, as
  commit notification advances. The old primary then makes the final
  old-group sends after it has a safe new epoch and boundary, as above.
  Old normal SEND completions release old-peer flags instead of changing
  the new epoch's peer table.
- calls `vsr_epochs_apply_allowed`, through `vsr_extension_apply_allowed`,
  for each entry it batches for application.
- calls `vsr_epochs_normal`, through `vsr_extension_normal`, from
  `vsr_protocol_normal`, which first asks `vsr_epochs_waiting` whether the
  replica may enter `NORMAL` at all.
- holds a `CHECK_EPOCH` duplicate's reply until `vsr_epochs_ready` holds.
- answers RECONFIGURE with `BUSY` until the phase is `STEADY`.
- asks `vsr_epochs_issued`, from `vsr_protocol_hard`, what a phase record that
  isn't in memory yet says.

The module calls back into `vsr_protocol_configuration`,
`vsr_protocol_hard`, `vsr_protocol_store`, `vsr_protocol_emit` and
`vsr_protocol_normal`. It reads the protocol's frontiers. It writes the
epoch phase, the previous membership, `hard_dirty`, `hard_sequence`,
`last_normal_view` and `replay`, and the status's state, view, role and
applied position.

**Transition** ([transition.md](transition.md)). The module calls
`vsr_transition_epoch_entered` on entry,
`vsr_transition_epoch_fence` for a waiting descriptor,
`vsr_transition_epoch_recover` and `vsr_transition_epoch` from
`EPOCH_FENCE`, `vsr_transition_redirect` to answer an older START_EPOCH, and
`vsr_transition_busy` to tell whether a round is still active. The transition
module asks `vsr_epochs_waiting` before it records `NORMAL`, and
`vsr_epochs_settling` before it adopts a checkpoint. It sends the NEW_EPOCH
redirects that this module consumes, and calls `vsr_epochs_discovered` for a
member without a store. It also restores the boot state before
`vsr_epochs_recovered` runs.

**Checkpoint** ([checkpoint.md](checkpoint.md)). The module asks
`vsr_checkpoint_adopting` before it records `STEADY`, and calls
`vsr_checkpoint_guard` (invariant 8). While the guard is set, the checkpoint
module drops no image, a witness trims nothing, and a witness publishes no
remote anchor.

**Validation** ([validate.md](validate.md)). Messages and entries arrive
already validated. Validation guarantees a well-formed descriptor whose
number equals its boundary, which past epoch 0 names its immediate
predecessor and a nonzero boundary; a nonzero number and no body on
EPOCH_STARTED; and a logged RECONFIGURE naming the next epoch. The module's
own checks for a previous membership and for the next epoch's number repeat
these.

## Failure handling

- **Inconsistent history.** Two cases latch `VSR_FAILURE_INVARIANT`
  through `vsr_fail`: a committed RECONFIGURE whose membership is not for
  the next epoch, which validation already rules out for a logged entry,
  and a later epoch whose boundary is below the local stable commit in the
  same restart number. In the crash-only model, either means the local
  history and the group's disagree.
- **Unusable messages.** A message from a wrong cluster, from self, from an
  unauthorized sender, or for a stale epoch, membership or boundary is
  consumed and changes nothing. A stale START_EPOCH is answered.
- **Lost messages.** Announcement and promise rounds restart on the retry
  timer until `STEADY`. Learners and members also retransmit START_EPOCH,
  which draws the promise again, so a lost EPOCH_STARTED costs a round. Once
  the group is in a later epoch it draws NEW_EPOCH, and the sender moves on.
- **Refused output or store.** When `vsr_protocol_emit` has no slot, the
  round keeps its cursor and the next poll retries. When
  `vsr_protocol_store` refuses, `persist_phase` returns false and the next
  poll retries it.
- **Failed sends.** A failed EPOCH_SEND completion restarts the rounds in
  any stage but `EPOCH_IDLE`. In `EPOCH_IDLE` the requester's
  retransmission covers it.
- **Crash and restart.** Every phase change is safe first (invariant 4),
  so `vsr_epochs_recovered` and `vsr_epochs_normal` rebuild the stage from
  the recovered phase. A waiting descriptor is not persisted; the
  persisted fence and the peers' redirects bring it back. Promises are
  collected again after a restart, and replayed commit notifications
  restore `successor` (see Restart).
- **Terminal states.** A `RETIRED` replica's poll does nothing.
  `vsr_epochs_stop` returns the module to `EPOCH_IDLE`. It clears the retry
  deadline, the waiting descriptor and the learner slot, and leaves the
  checkpoint guard as it is.

## Tests

- `tests/integration/epochs.c`:
  - handoff into the same members and into a disjoint group;
  - promotion of a witness;
  - stale-seed discovery across one or three epochs, by a member and by a
    learner;
  - late admission of a learner;
  - who may report a later epoch;

  each under both durability policies.
- `tests/regression/full_group_outage.c`: with overlapping and disjoint groups,
  crashes at successive handoff steps and retains durable or mixed store
  prefixes. At most `f` new members had installed; the new group reaches
  STEADY, preserves the boundary and serves a new command. It also checks
  the disk prefix at SEND and the boundary-only offer of a recovering donor
  (invariants 5, 6 and 11).
- `tests/regression/boundary_from_view_change.c`: a boundary learned in
  `VIEW_CHANGE` or during log selection installs directly (invariant 2).
- `tests/regression/donor_changes_view.c`: a member installs from a donor that
  started a view change before enough others had installed, and the group reaches
  `STEADY` (invariants 5 and 7).
- `tests/regression/epoch_announcement_recovery.c` and
  `review_epoch_recovery_vote.c`: a lost-state member reached by
  START_EPOCH or NEW_EPOCH restarts quorum recovery instead of installing
  from one donor (invariants 3 and 11).
- `tests/regression/next_epoch_before_steady.c`: an `INSTALLED` backup that
  commits the next boundary finishes its handoff (invariant 7).
- `tests/regression/stranded_handoff.c`: a learner and a removed member whose
  promises were lost hear of the next epoch when they ask. The learner follows,
  and the removed member retires, also when it lacks epoch 1's boundary or holds
  epoch 2's (invariant 12).
- `tests/regression/restart_seed.c`: a replica whose known members have all
  retired while it was down learns the later epoch from a member of its seed
  (invariant 1). One that the epoch names ends `NORMAL`, and a member that it leaves
  out retires. A learner that missed an epoch while it ran also ends `NORMAL` in the
  group that names it next: that group tolerates it and serves without it until it
  is started again.
- `tests/regression/skipped_removal.c`: a member that missed its removal and
  learns a later epoch directly retires, also without a store and when one more
  epoch comes before its record is stored. A learner that skips the same epochs
  follows, also when one of them admitted it and another removed it, and a
  member that the previous group names hands over first (invariant 12). Both
  tests restart each retired replica, under both durability policies.
- `tests/regression/fence_before_normal.c`: a view change or a quorum recovery
  that completes while a descriptor waits for its fence doesn't enter `NORMAL`,
  in epoch 0 and in a `STEADY` epoch 1. The member then enters the next epoch,
  follows one more, and drops a replaced checkpoint (invariants 3 and 8).
- `tests/regression/hard_state_continues.c`: a record built while one of
  `NORMAL`, `INSTALLED` or `STEADY` isn't taken up keeps what it said: `STEADY`
  after `NORMAL`, a commitment after `STEADY`, the fence after any of them, and
  an offer after `INSTALLED`. A later view and a later epoch end it. `STEADY`
  and the RESTORE of a transfer, in either order, leave a demoted member a
  witness (invariants 4 and 10).
- `tests/regression/recovery_into_handoff.c`: a lost-state member recovers
  into an `INSTALLED` group and lets it reach `STEADY`.
- `tests/regression/recovery_before_boundary.c`: a lost-state member that
  voted in the next epoch waits in the old one until its boundary is settled,
  then recovers in the next from a quorum, or retires when it is left out; a
  witness waits too when the history it recovers already shows the boundary as
  committed (invariants 10 and 11).
- `tests/regression/admitted_recovery.c`: a replica that a RECONFIGURE admitted
  and that restarted without its state recovers from a quorum, also when an
  epoch that doesn't name it or has `f = 0` comes first; a whole group of
  learners that owe nothing installs from one donor (invariant 11).
- `tests/regression/seeded_recovery.c`: a member that starts without a store
  and with the current membership as its seed recovers from a quorum, installs
  the epoch and votes, and again after it loses its store once more; with
  `f = 0` it stays `RECOVERING` (invariant 11).
- `tests/regression/demoted_before_installed.c`: a witness that one epoch
  makes full and the next demotes or removes before it installed the first
  installs the next one, or retires; a full member that is demoted or removed
  waits for its application and stored results first (invariant 5).
- `tests/regression/learner_follows.c` and `learner_restart.c`: learners
  follow later epochs, collect promises, return to `WARMING` and survive
  restarts (invariant 10).
- `tests/regression/dead_backup_apply.c`: a RECONFIGURE replaces a dead
  member, whether the SENDs to it end RETRY or never complete, and the new
  group reaches `STEADY` without it.
- `tests/regression/check_epoch_in_handoff.c`: a member and a learner that copy
  a log with a CHECK_EPOCH past the boundary, and a member that restarts with one
  in phase `TRANSFERRING` or `INSTALLED`, reach `STEADY` and apply it then
  (invariant 9).
- `tests/fuzzy/cluster.c`: the seeded scheduler proposes RECONFIGURE and
  CHECK_EPOCH requests (`tests/fuzzy/scenario.c`) under faults, and checks
  convergence to `STEADY`.

## Known limits

- Readiness can wait on an unavailable full member, and a membership that
  names more members than its `f` that lost their state, or are learners of an
  earlier epoch (decisions/late-learner-counts-as-unavailable), may never reach
  `STEADY`. Both follow from the contract
  ([docs/protocol.md "Epoch handoff and witnesses"](../../protocol.md#epoch-handoff-and-witnesses));
  the core does not detect either.
