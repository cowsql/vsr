# Membership changes in iocluster (flag 32)

The draft of the family that closes `open/test-io-cluster-scheduler`. The
change that builds a part moves it into `docs/design/` as built: a new
`docs/design/iocluster-members.md` for the family (`iocluster.md` is near its
40 KiB limit), and the lines of `iocluster.md` that it makes false.

Words used here: a *replica* is one identity, with its store; a *node* is a
machine of the simulated world, which holds one replica or none; the *group*
is the members of the latest committed membership.

## What a run draws

Under flag 32 the world has 7 nodes. The group starts as today, three to five
full members on the first nodes, in epoch 0; the other nodes are open and hold
no replica. Between and during all the other faults the family starts learners,
admits them, removes members, lets a member die and replaces it, and clears the
nodes of replicas that are gone. The group keeps three to five members, all
full, with `f = (n - 1) / 2`. After the faults stop, every member of the last
group ends NORMAL and STEADY in its epoch.

Without flag 32 nothing changes: no draw, no schedule, no byte of output
(`iocluster.md` invariant 2).

## Nodes and replicas

1. A node holds at most 4 replicas in a run, one after the other. The replica
   ids of node `i` (from 0) are `i + 1 + 7 g`, for `g` from 0 to 3, so
   `ioc_index` finds the node of any id, and all 28 are authorized on their
   nodes when the world opens. An id is never used twice.
2. A replica is, in this order: a *learner*, which no proposal has named; *in
   force*, while a configuration in force names it; *removed* after that.
3. A node is *cleared* when its replica is gone for good: its engine is crashed
   and started again with no replica. The next replica of that node has a new
   id, so a new directory and an empty store. The old files stay.
4. A restarted replica and a new one are both seeded with the known membership,
   what an operator would give them (`docs/vsr-api.md` "Initialization"). A
   restarted replica that the seed doesn't name passes `join_role` FULL, or it
   would come back as a witness when no store survives.

Rejected: a second replica on a member's node for the learner, since one crash
would take both; authorizing ids as they come, since every engine's table would
grow with the run.

## Configurations in force

The program keeps three, each a membership with its epoch, count 0 when there
is none:

- `known`: the latest one known to be committed. Without flag 32, always the
  group the run started with.
- `proposed`: the RECONFIGURE under way, from its first send until it is known
  to be committed.
- `previous`: the one before `known`, until the handoff is done.

Transitions:

- A proposal is *known to be committed* at the first of: its OK reply; a
  replica that is up whose `status.configuration->current` has its epoch; a
  reply whose membership has its epoch. No other evidence is needed: an
  uncommitted proposal never introduces an epoch (`docs/protocol.md` "Epoch
  handoff and witnesses"). Then `previous` becomes `known`, `known` becomes
  `proposed`, and `proposed` is empty.
- The *handoff is done* once a NORMAL member of `known` reports phase STEADY in
  that epoch, or any replica a later epoch: a quorum has promised to keep the
  history, which is what a CHECK_EPOCH would certify. Then `previous` is empty.
  NORMAL matters: a replica that found no store shows its seed, which is
  `known`, as a STEADY epoch until it has discovered the group.

## Failure budget

In each configuration in force, at most its `f` members owe a recovery or are
dead. A replica that no configuration in force names may be lost at any time.
This replaces the count over one group; a member *owes a recovery* as
`iocluster.md` "Failure budget" says, and a learner's debt lasts until it is
NORMAL as a member.

Rejected: the core scheduler's rule, the smallest `f` over the union of all
memberships any live replica holds. A dead member would then forbid every other
crash until the last straggler has moved, which are the schedules wanted here.

A membership is proposed only if at most its `f` members are down or owe a
recovery (`docs/protocol.md`: the adapter must not propose another).

One debt is missed. Under `VSR_DURABLE` a learner that crashed with a READY store
that holds nothing durable yet counts as owing nothing, yet the core has it
recover from a quorum, so a proposal can name more than `f` such learners (seed
170 of profile 188). Kept as a known limit of the test: counting the debt would
move every schedule of flag 32, and the stuck group is what
open/learner-cannot-prove-it-never-voted describes.

## The administrator

One client, `iow_client(25)` (`IOC_ADMIN`, after the base's 8 and the 16 of the
programs), sends the RECONFIGUREs; `max_clients` grows by one for it. It has one
request open at a time and sends by the rules of the base's clients: the same
number and body again after NOT_PRIMARY, BUSY (the answer while the last
handoff is unfinished) and NEW_EPOCH, after a wait with no reply, and after the
member it waits on crashes. The routing epoch stays the one before the
proposal's. It sends to the primary a reply named, else to a drawn replica that
is up and that `known` or `proposed` names. It is moved on between the world's
rounds (the `drive` hook). A proposal is never given up, but while it isn't
known to be committed no send, a resend included, goes out to a group that lacks
more than its `f` members: if no earlier send reached the log, this one would
propose it. The next proposal waits until the last one is answered.

Any other status but STALE_REQUEST to an earlier number fails the run.

## Actions

| Action | Weight, when possible | What it does |
| --- | --- | --- |
| join | 2, while fewer than two learners are there and a node is free, has an id left and a disk with no fault drawn on it | Starts a full learner with `VSR_START_JOIN` on a drawn such node, its directory made durable (`iow_sync_root`), fetching over a caller stream or not as drawn |
| propose | 2, with no proposal open, the last one answered, and one of its kinds possible | Sends one of: replace a member by a ready learner (3), add a ready learner (2, below five members), remove a member (2, above three) |
| kill | 1, with no member dead, the budget allowing it and a learner or a free node there | A drawn member that is up, in any state, crashes and is not started again; it counts in the budget, under `VSR_DURABLE` too, and its files take no damage |
| clear | 1, when there is a candidate | Clears the node of a removed replica, or of a learner that isn't ready |

- A learner is *ready* when it is up, not failed, WARMING in the known epoch
  with phase STEADY. One that owes a recovery may be ready; it counts above.
- The member replaced or removed is the dead one if there is one, else a drawn
  one, the primary as likely as another.
- At most two learners at once.

Other families and the base see every replica: they crash, damage, cut off,
fill, hang and starve learners and removed ones too, within the budget. What
changes for them:

- The base crashes while every member of `known` is available, any replica the
  budget allows. It starts again any replica that is down, but not a dead one,
  nor a removed one that owes a recovery: no group is left for it to recover
  from, so its node is only cleared.
- The base's clients send to replicas that `known` names. NEW_EPOCH is a reply
  they are allowed, and they send again after it.
- Flag 8's aimed crash counts a log made by `VSR_START_JOIN` too: until the
  learner publishes a checkpoint, only the log's own creation covers its name,
  as after a `VSR_START_NEW`.
- What a family keeps about a node (a file to remove at its next start, a crash
  to come) ends when the node is cleared.

## Engine sizes

Under flag 32, `links` is 2 x 6 + `streams` with no spare (its draw is still
made, and its value dropped), `authorizations` 32, and the pool's share
follows. At most 18 links, the figure of a group of five without its spare:
the reserve plus 4 is then at most 127 slabs, within the 128 of the draw and of
`io_world`'s payload bank. With the spare kept it would reach 135 and the draw
would abort.

## Oracles

I1 to I5 hold for every replica, learners and removed ones included; the
administrator's requests are in I1. Changed and new:

- **I6** The last group is `known` once no proposal is open. Within the 60 s,
  the administrator's request is answered, and every member of that group, all
  of them up, is NORMAL in one view, in its epoch, with phase STEADY, with
  every answered request applied, waiting for nothing. Learners and removed
  replicas owe nothing there.
- **I7** crashes a drawn member of the last group.
- **I8** allows NEW_EPOCH under flag 32.
- **I11 One membership per epoch.** Whatever a replica that is up reports as its
  current configuration, and whatever membership a reply carries, is for its
  epoch the membership proposed for that epoch (the first group for epoch 0):
  the same ids, roles and `f`. The epoch a replica reports never goes back
  while it runs, from the moment it has left STARTING: until its store is loaded
  it shows its seed, which may be of a later epoch than the store's. No seed or
  example is known to need that exemption.

## End phase

No action is drawn any more. A dead member that a configuration in force still
names may be started again: its disk is as the crash left it. Every other
replica that is down is started again by the rule above, the administrator's
request is sent until it is answered, and I6, I7 and I6 follow.

## Client programs (flag 256 with flag 32)

- A program starts with the known membership as its seed, with room for five
  members. One that restarts with its saved state has its image's.
- An attempt, read or query to a replica that its node no longer holds, or that
  is down, is lost.
- NEW_EPOCH is allowed for lanes and reads, and I11 checks the membership it
  carries. The library must follow it by itself. The core answers no query with
  it, so the count of those is always 0.
- The program is told the known membership (`vsr_client_learn`) only when none
  of the members its library holds is in `known` any more: then nobody it could
  ask is left, and a deployment's discovery answers. No seed of make check gets
  there: `ioc_clients_examples` alone shows it.
- The key-value model passes over the administrator's entries in the history.

## Not drawn

Witnesses and role changes, an `f` below the greatest, a disjoint group,
CHECK_EPOCH, and a group below three members: the core's scheduler draws them
(`tests/README.md`, flag 32). The request asks for learners, joins, removals and
replacement.

## Defects a run may meet

A seed that fails in one of these ways is that record's, not a new one. If the
record has no iocluster replay yet, add the line.

| What I6 shows | Record |
| --- | --- |
| Installed members climb through views, the others stay TRANSITIONING in TRANSFERRING | open/epoch-transfer-needs-normal-donor |
| A member stays WARMING or TRANSFERRING in an old epoch, and everyone it knows has retired or is gone | open/discovery-sources-all-retired |
| Under `VSR_REPLICATED`, a member stays RECOVERING in a view above its group's | open/recovery-refuses-lower-view |
| A backup stays VIEW_CHANGE in its primary's view with no room in its log: it holds another uncommitted entry at an op than the primary | open/full-log-keeps-a-stale-tail |
| A member holds the whole history and waits in TRANSFERRING with entries unapplied | open/check-epoch-blocks-transfer is the same wait, with a CHECK_EPOCH, which no run sends: without one it is new |
| A member started again with no store, and a seed past epoch 0 that names it, stays TRANSITIONING in TRANSFERRING with the whole history applied and stored, while the others are NORMAL | open/seeded-recovery-never-installs |
| Under `VSR_DURABLE`, more than `f` members that crashed as learners with nothing durable stay RECOVERING, and the NORMAL ones are too few to answer them | open/learner-cannot-prove-it-never-voted |
| A NORMAL member never takes an epoch it has learned | None: fixed by this goal (`vsr_protocol_normal` leaves the state alone while a descriptor waits, `tests/regression/fence_before_normal.c`) and its record deleted. A seed that shows it is new |

One failure comes before any action: under flags 1 and 2 the warm start may
wait for a checkpoint that an idle member defers for good
(open/test-iocluster-warm-checkpoint-deferred). It is the test's defect, not the
core's; its seed is replaced like the others.

A learner stuck in INSTALLED (open/removed-donor-left-behind) is never ready and
is cleared in the end; a removed replica that warms as a learner
(open/removed-member-warms-as-learner) breaks no oracle.

## What make check runs

Profile 36 (flags 4 and 32) joins the defaults, with seeds 4, 11 and 12 (3 fails
on open/epoch-transfer-needs-normal-donor), and profile 1983 takes the place of
1951 (1983 is 1951 and 32), with seeds 3, 13 and 15, within a minute on one core
for the whole program. A seed that fails on a recorded defect is replaced, for
that profile, by the next one that passes: 11, 12 and 14 of 1983 fail on
open/epoch-transfer-needs-normal-donor. Under profile 1727, which is 1983 without
the client programs, 6 of seeds 1 to 8 fail on recorded defects.

## Names shared by the changes

In `tests/fuzzy/iocluster.h`, beyond what the nodes change adds (`ioc.nodes`,
`ioc_member.replica`, `ioc_index`):

```c
#define IOC_MEMBERSHIP 32u /* in enum ioc_flag */
#define IOC_NODES 7u       /* ioc.nodes under flag 32 */
#define IOC_ADMIN (IOC_CLIENTS + IOC_INCARNATIONS + 1u)

struct ioc_configuration {
    uint64_t epoch;
    uint32_t count; /* 0: none. */
    uint32_t f;
    struct vsr_member members[IOW_MEMBERS];
};

/* In struct ioc_run; `known` is set in every profile. */
struct ioc_configuration known, proposed, previous;

bool ioc_names(const struct ioc_configuration *c, uint64_t replica);
/* Whether the budget holds if the replicas of these nodes owed too. */
bool ioc_may_owe(uint32_t nodes);
/* I11 for a membership seen in a status or a reply. */
void ioc_check_membership(const struct vsr_membership *seen);
```

Built besides, in the same header: `ioc_membership`, `ioc_in_force`,
`ioc_propose`, `ioc_commit`, `ioc_gone`, `ioc_clear`, `ioc_disk_faulted`,
`ioc_members_examples`, `IOC_GENERATIONS`, `struct ioc_changes` (the last line's
counts), `named`, `dead` and `epoch` in `ioc_member`, and the family hook
`cleared`. Where this plan and `docs/design/iocluster-members.md` differ about
what is built, that document holds.
