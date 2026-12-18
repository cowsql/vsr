# Membership changes in the seeded I/O scheduler

Covers: `tests/fuzzy/iocluster_members.c`
Contract: `tests/README.md` "Seeded I/O scheduler"; the rules an operator keeps are in `docs/vsr-api.md` "Initialization" and `docs/protocol.md` "Epoch handoff and witnesses"
Tests: the program checks itself, and works the examples of "Tests" before the runs that make check does.

## Purpose

Under flag `32`, `tests/fuzzy/iocluster` ([iocluster.md](iocluster.md)) changes
its group's membership between and during all its other faults: learners start
and are admitted, members are removed, a member dies and is replaced, and the
nodes of replicas that are gone are cleared for the next ones. After the faults
stop, every member of the last group ends `NORMAL` and `STEADY` in its epoch.

Words used here: a *replica* is one identity, with its store; a *node* is a
machine of the simulated world, which holds one replica or none; the *group* is
the members of the latest committed membership.

`tests/fuzzy/iocluster.c` holds what the other families need of it: the
configurations in force, the budget over them, I11, and the rule of who is
started again.

## Invariants

1. **An id is used once.** Node `i`, from 0, holds at most 4 replicas in a run,
   one after the other, with the ids `i + 1 + 7 g`, `g` from 0 to 3.
   `ioc_index` finds the node of each, and all 28 are authorized on their nodes
   before the nodes open.
2. **The budget holds in every configuration in force** ("Failure budget"), for
   every family's crash and damage. It is checked after every action.
3. **No proposal is beyond its own `f`.** A RECONFIGURE is sent only while at
   most `f` members of the group it names are down or owe a recovery, as the
   budget counts them: "Known limits" names a debt it misses.
4. **The group keeps three to five members**, all full, with
   `f = (n - 1) / 2`.

## How it works

### Nodes and replicas

The world has 7 nodes. The group starts on the first three to five, in epoch 0;
the other nodes are open and hold no replica.

A replica is, in this order: a *learner*, which no proposal has named; *in
force*, while a configuration in force names it; *removed* after that.

A node is *cleared* when its replica is gone for good (`ioc_clear`): its engine
crashes, if it is up, and starts again with no replica. The old files stay, and
the next replica has a new id, so a new directory and an empty store. What a
family keeps about the replica ends with it, in its `cleared` hook: the disk
family's fault and the crash it had to come, the damage family's rot and the
file it had to remove.

A replica that starts, new or again, is seeded with the known membership, what
an operator would give it. One started again that the seed doesn't name passes
`join_role` `FULL`, or it would come back as a witness when no store survives.

Rejected: a second replica on a member's node for the learner, since one crash
would take both; authorizing ids as they come, since every engine's table would
grow with the run.

### Configurations in force

The program keeps three (`struct ioc_configuration`), each a membership with its
epoch, count 0 when there is none:

- `known`: the latest one known to be committed. Without flag `32`, always the
  group the run started with.
- `proposed`: the RECONFIGURE under way, from its first send until it is known
  to be committed.
- `previous`: the one before `known`, until the handoff is done.

A proposal is *known to be committed* at the first of: its `OK` reply; a replica
that is up whose `status.configuration->current` has its epoch; a reply whose
membership has its epoch. No other evidence is needed, since an uncommitted
proposal never introduces an epoch. Then `previous` becomes `known`, `known`
becomes `proposed`, and `proposed` is empty (`ioc_commit`).

The *handoff is done* once a `NORMAL` member of `known` reports phase `STEADY` in
that epoch, or any replica a later epoch: a quorum has promised to keep the
history. Then `previous` is empty. `NORMAL` matters: a replica that found no
store shows its seed, which is `known`, as a `STEADY` epoch until it has
discovered the group (`docs/vsr-api.md` "Initialization").

Statuses are read after each action and replies as they come, so a configuration
may be held in force a little longer than it is, never shorter.

### Failure budget

In each configuration in force, at most its `f` members owe a recovery or are
dead (`ioc_may_owe`). A member *owes a recovery* as [iocluster.md](iocluster.md)
"Failure budget" says. A learner's debt lasts until it is `NORMAL` as a member.
A replica that no configuration in force names may be lost at any time.

With a group {1, 2, 3} whose member 3 is dead and a ready learner 4, the proposal
is {1, 2, 4}, `f` 1. While it is open neither 1 nor 2 may come to owe a recovery,
since the old group would lack two; 4 may.

Rejected: the core scheduler's rule, the smallest `f` over the union of all
memberships any live replica holds. A dead member would then forbid every other
crash until the last straggler has moved, which are the schedules wanted here.

**Who is started again.** Not a dead replica, nor a removed one that owes a
recovery, for which no group is left (`ioc_gone`): its node is only cleared.
Every family that starts replicas asks.

### The administrator

One client, `iow_client(25)` (`IOC_ADMIN`), sends the RECONFIGUREs; `max_clients`
grows by one for it. It has one request open at a time and sends by the rules of
the base's clients: the same number and body again after `NOT_PRIMARY`, `BUSY`
(the answer while the last handoff is unfinished) and `NEW_EPOCH`, after a wait
with no reply, and after the member it waits on crashes. The routing epoch stays
the one before the proposal's. It sends to the primary a reply named, else to a
drawn replica, up and named by `known` or `proposed`. It is moved on between the
world's rounds (the `drive` hook). A proposal is never given up, but while it
isn't known to be committed no send goes out that invariant 3 forbids: if no
earlier one reached the log, this one would propose it.

Any other status but `STALE_REQUEST` to an earlier number fails the run.

### Actions

The family's weight is the sum of what it can do:

| Action | Weight, when possible | What it does |
| --- | --- | --- |
| join | 2, while fewer than two learners are there and a node is free, has an id left and a disk that is neither full nor failing | Starts a full learner with `VSR_START_JOIN` on a drawn such node, its directory made durable (`iow_sync_root`), fetching over a caller stream or not as drawn |
| propose | 2, with no proposal open, the last one answered, and one of its kinds possible | Sends one of: replace a member by a ready learner (3), add a ready learner (2, below five members), remove a member (2, above three) |
| kill | 1, with no dead member in force, the budget allowing it and a learner or a free node there | A drawn member of `known` that is up, in any state, crashes and is not started again; it counts in the budget, under `VSR_DURABLE` too |
| clear | 1, when there is a candidate | Clears the node of a removed replica, or of a learner that isn't ready |

- A learner is *ready* when it is up, not failed, `WARMING` in the known epoch
  with phase `STEADY`. One that owes a recovery may be ready; it counts in
  invariant 3.
- The member replaced or removed is the dead one if there is one, else a drawn
  one, the primary as likely as another.

The other families and the base see every replica: they crash, damage, cut off,
fill, hang and starve learners and removed ones too, within the budget. The base
crashes a replica while every member of `known` is available, and its clients
send to replicas that `known` names; `NEW_EPOCH` is a reply they are allowed, and
they send again after it. A dead replica's files take no damage: they stay as
the crash left them.

### Engine sizes

Under flag `32`, `links` is 2 × 6 + `streams` with no spare (its draw is still
made), since 7 nodes leave the pool no slab for one; `authorizations` is 32. The
pool's share is then at most 127 of the 128 slabs.

### Oracles

I1 to I5 hold for every replica, learners and removed ones included, and I1 for
the administrator's requests. Changed and new:

- **I6** The last group is `known` once no proposal is open. Within the 60 s the
  administrator's request is answered, and every member of that group, all of
  them up, is `NORMAL` in one view, in its epoch, with phase `STEADY`, with every
  answered request applied, waiting for nothing. Learners and removed replicas
  owe nothing there.
- **I7** crashes a drawn member of the last group.
- **I11 One membership per epoch.** Whatever a replica that is up reports as its
  current configuration, and whatever membership a reply carries, is for its
  epoch the membership proposed for that epoch (the first group for epoch 0):
  the same ids, roles and `f`. The epoch a replica reports never goes back while
  it runs, from the moment it has left `STARTING`: until its store is loaded it
  shows its seed, which may be of a later epoch than the store's. I11 is checked
  without flag `32` too, where every epoch is 0.

### End phase

No action is drawn any more. A dead member that a configuration in force still
names is started again; its disk is as the crash left it. Every other replica
that is down is started again by the rule above, the administrator's request is
sent until it is answered, and I6, I7 and I6 follow.

### Output

The header has a line `membership:`. The last line of a run counts the learners
started, the additions, removals and replacements proposed, all committed by
then, the deaths and the nodes cleared, and gives the last epoch and group. The
trace names members by their nodes and says which replica a join or a clear is
about.

## Edges

- **The scheduler** ([iocluster.md](iocluster.md)) owns the configurations, the
  budget, the crashes and restarts, the oracles and the end phase. The family
  proposes through `ioc_propose`, and I11 (`ioc_check_membership`) or the
  administrator's answer commits (`ioc_commit`).
- **I/O world** ([harnesses.md](harnesses.md)): `iow_replica_seed` and
  `iow_reconfigure_to` take a membership, and every attach its own id.

## Failure handling

A failed wait also prints the three configurations and the administrator's
request. A seed that fails on a recorded defect is that record's: the ones a run
meets are open/epoch-transfer-needs-normal-donor,
open/discovery-sources-all-retired, open/recovery-refuses-lower-view,
open/full-log-keeps-a-stale-tail, open/seeded-recovery-never-installs and
open/learner-cannot-prove-it-never-voted. A replica stuck outside the group
(open/removed-donor-left-behind, open/removed-member-warms-as-learner) breaks no
oracle: a learner that is never ready is cleared in the end.

## Tests

`make check` runs profile 36 (flags `4` and `32`) with seeds 4, 11 and 12. In each
of them learners join, and members are added, removed, replaced, die and have
their nodes cleared. Seed 3 fails I6 by open/epoch-transfer-needs-normal-donor.
It also runs profile 1983, every flag, with seeds 3, 13 and 15, whose client
programs follow the group through its epochs ([iocluster.md](iocluster.md)
"Clients"). Seeds 11, 12 and 14 fail I6 by the same record, and the warm start of
seed 16 ends in open/test-iocluster-warm-checkpoint-deferred.

`ioc_members_examples` works the example of "Failure budget" without a world, and
one for each configuration in force that only that one refuses.

## Known limits

- Under `VSR_DURABLE` the budget counts a learner that crashed as owing nothing
  once its store was `READY`, though the store may hold nothing durable yet and the
  core then has it recover from a quorum. So a proposal may name more than `f` such
  learners (open/learner-cannot-prove-it-never-voted).
- Not drawn: witnesses and role changes, an `f` below the greatest, a disjoint
  group, CHECK_EPOCH, and a group below three members. The core's scheduler draws
  them (`tests/README.md`, flag `32`).
- With other families' faults many seeds end in
  open/epoch-transfer-needs-normal-donor: 2, 4, 7 and 8 of seeds 1 to 8 under
  profile 1727, and 61 of seeds 1 to 170 under profile 188, these told by the
  members' final states alone.
