# Bring vsr back to the paper

Status: draft. The project owner asked for the assessment; he hasn't agreed to the plan yet.

Read for this: "Viewstamped Replication Revisited" (Liskov and Cowling), sections 2 to 8; main at
`54cd683ec6be` (protocol contract, model, the recovery, epoch and transfer docs, about twenty
decisions, the open records near them); the pull requests merged into `g768`. The design documents
were read, not the C code.

## The rule

vsr keeps to the ideas of the paper, in both durability modes. A case that the paper treats as a
permanent failure is one in vsr too: it is reported, and nothing clever is tried.

What the paper says about the limit:

- VR is reliable and available "when no more than a threshold of f replicas are faulty" (2.2).
- "A replica is considered failed until it has recovered its state" (8.2). It recovers only with
  `f + 1` answers from others that are NORMAL (4.3).
- Nodes that write to disk before they send rejoin at once, "assuming the disk is intact" (4.3).
  That is `VSR_DURABLE`. A lost disk is lost state.
- A group has at least 3 members (7.1), so `f >= 1`.

So more than `f` members without their state is the end of the group. In replicated mode a restart
counts as lost state; in durable mode only a lost or damaged disk does.

## Main

### As in the paper

Normal operation, choice of the log in a view change, quorum recovery with a nonce, rejoining
from an intact disk, checkpoints and state transfer, epochs and CHECK_EPOCH, warming up new
members, batching, causal reads at backups.

### Goes past the paper's limit: undo

1. **A member that lost its state in a group with `f = 0` is rebuilt from one donor**
   (`vsr_transition_epoch_recover`, docs/protocol.md "Epoch handoff and witnesses"). The paper has
   no such group, and the loss is more than `f`. Two open bugs come from it:
   `open/faultless-primary-reuses-op` (members can commit different entries) and
   `open/lost-state-installs-partial-log`. Without the rebuild neither can happen. A member whose
   seed names such an epoch already stays RECOVERING; the other case should do the same.
2. **A lost group says nothing.** With more than `f` members recovering, each waits for ever and
   the host isn't told. This isn't a departure, but the permanent error is missing.

### Own technique, within `f` failures: simplify

3. **A learner settles its debt** (`decisions/learner-settles-its-debt`, landed with task 884). A
   learner that restarted without its state asks a quorum of a group it isn't in to prove that it
   never voted. The paper has nothing like it. Without it such a learner counts as one of the `f`
   unavailable members of the group that admits it and recovers there by quorum, which is the
   paper's way. An operator who wants to avoid that starts a replica that never voted with JOIN and
   an empty store. The debt itself (`decisions/lost-learner-recovers-by-quorum`) stays: it is the
   paper's recovery, carried into the next group.

### Less than the paper promises: fix

4. `open/epoch-fence-restart-owes-recovery`: a durable member with an intact disk that crashes in a
   short window of a membership change must be recovered by a quorum. The paper lets it rejoin at
   once. Pull request #306 removes this record on the goal branch; only that part is wanted.

### Additions to keep, each with its reason

| Addition | Why it stays |
| --- | --- |
| A new primary confirms votes in a round (`votes-confirmed-in-rounds`) | Closes a hole with at most `f` failures: a vote sent before a crash is counted after the voter recovered below that view |
| Recovery waits while a membership change is undecided | The paper's recovery during a reconfiguration, made exact |
| Linearizable reads ask a quorum | The paper uses leases, which need clocks. Asking a quorum needs none |
| A view rises only once a quorum called for it (`view-called-by-quorum`) | Timeouts only. Keeps a cut-off member from removing a healthy primary again and again |
| Witness rules (4 decisions, 1 open record) | The paper gives witnesses one paragraph. They can't work without rules for trimming and recovery |
| Removed members retire, a restarted replica asks its seed | The paper's "shuts down" and "informs the sender", spelled out |
| A damaged log counts as a lost disk | The paper's "assuming the disk is intact" |
| Full, slow and failing disks, log room, moved tails | Storage engineering. The paper says nothing about it |

Witnesses are the largest group of own rules. Whether vsr needs them is a question of its own.

## The goal branch `g768`

Nothing of it is in main. Every merged change serves the restart round:

| Pull request | What | Verdict |
| --- | --- | --- |
| #301 | restart number in views, offers, hard state, wire and store formats | drop |
| #302 | reads refused for positions lost in a restart | drop |
| #303 | client library reports a restart | drop |
| #304 | stores restore a lower or empty base | drop |
| #305 | test histories for each restart number | drop |
| #306 | handoff after a power cut with intact disks, flushes in replicated mode | drop, but redo its fix of item 4 on main |
| #307 | joining a later restart number | drop |
| later | separating a restored prefix from a whole history; the round itself | drop, stop |

Perhaps worth keeping: the test crash that keeps a chosen part of the unflushed writes, and the
split of the two largest contract documents. Task 768 was asked to say what else.

## Earlier rulings this ends

- A replicated group comes back by itself from the best surviving copy.
- Clients learn of it from a restart number in every reply.
- A durable group that lost more than `f` disks goes on at an operator's word.
- The survivor guarantee (messages 2255, 2270) and the ranking of copies (cards 930 and 931).

"A crashed node can always start again" holds with at most `f` members without their state.
Shortage of memory, disk or network still never stops a node, and full disks still stop writes.

## Plan

1. Cancel tasks 768 and 769. Their branch is not landed.
2. One small milestone from main:
   - **permanent-loss**: items 1 and 2. A member that knows of more than `f` members of its group
     recovering, itself included, says so in its status. So does a member without its state in a
     group with `f = 0`. The single-donor rebuild for `f = 0` goes, and both open records with it.
     Check: in both modes, a scripted group of three with two members that lost their state reports
     the loss on every live member and serves nothing; with one such member it recovers and never
     reports it; the two schedules of the open records end in the report.
   - **fence-restart**: item 4. Check: `crash_in_transfer` in `tests/regression/donor_changes_view.c`
     without the part that skips the window.
   - **plain-learners**: item 3.
   - The rule above goes into `DESIGN.md`, and a list of the kept additions with their reasons into
     `docs/design/model.md`, so that later work is judged by it.
   - No campaigns; short scripted tests only.

## Open questions

1. How the loss is reported. Recommended: a flag in `vsr_status`, with the member staying
   RECOVERING. It needs no new message, since a recovering member already sends RECOVERY to every
   other one, and a report made too early clears itself. Latching FAILED would need a proof that all
   of them were recovering at one moment.
2. Whether vsr needs witnesses at all. Recommended: leave them for now and ask separately.
