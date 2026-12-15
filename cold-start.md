# The second milestone: a group comes back after an outage of all its nodes

A draft, to be offered once the goals of `goals.md` have landed. The goals below are in
the form that `goals.md` needs. The owner has settled what clients see and the durable
case; the points under "Settle in the design" are the builders'.

## cold-start: A replicated group comes back after an outage of all its nodes

**Problem.** Under `VSR_REPLICATED` a restarted member recovers from `q = n - f`
others that are NORMAL. With more than `f` members recovering at once that never
happens again, even with every disk intact. One power cut does this to a whole
group.

**Rule.** The group comes back by itself with what the disks kept. The mode gives
up durability, not availability: operations answered shortly before the outage may
be gone, and vsr says so.

**Change.** A new round, run only when ordinary recovery is impossible:
- *When.* Every member has answered, and the members that are stuck are more than
  `f`. Stuck means RECOVERING without the `q` answers it needs: a member that has
  them will finish. An operator may name a member that is gone for good. It then
  counts as stuck and its answer isn't waited for, as long as `q` others take part.
  Two halves of a group can't both have `q`, so one call on one node is enough.
- *An answer is a promise.* Until the round ends or is given up, the member doesn't
  vote, commit or finish an ordinary recovery. The design says how a round that is
  given up frees it.
- *What wins.* The best offer by `(epoch, last_normal_view, log_end)`. A history
  whose installation hadn't finished is marked as such, as its `last_normal_view`
  doesn't describe it. An offer counts only if its checkpoint can be installed from
  some member.
- *No empty start.* A member whose store was missing or set aside says so and
  offers nothing. With more than `f` of those, the round waits for the operator.
- *A number of its own.* The last views may be gone from every disk, so "the next
  view" may have been used. The group goes on under a restart number that orders
  before the view, is stored in the hard state and is carried by every message. The
  members flush it before they go on: the one time this mode waits for a flush. A
  new epoch with the same members may serve as that number, if the design shows it
  safe.
- *Members that come late*, learners included, whether they restarted or were only
  cut off: they drop their log, commitment and application state and rebuild from
  the group. Today a commitment never goes back, and such a member would fail at
  every start. List each fence this relaxes.
- *Reporting.* The status gives the restart number and the position from which
  operations may be gone.
- *Clients.* Every reply carries the restart number, so a client learns that its
  latest writes may be gone. The client library reports the change and keeps the number
  next to `min_op`. A causal read whose `min_op` belongs to an earlier number, and lies
  past what is known to have survived, gets an answer of its own. Today `min_op` is
  compared with the applied position alone (`src/reads.c`), so once the new history
  passes that position the read would succeed without the lost write.
- *`VSR_DURABLE`.* A group that lost more than `f` disks can't come back by any other
  rule. The operator's call starts the round for it too. It never happens by itself,
  since the members that are left may lack writes that were acknowledged.

Settle in the design, before any code: a crash during the round, and an outage in
the middle of a membership change.

**Does not change.** Recovery with at most `f` members down.

**Check.** `memory_cluster` first gains a crash that keeps a chosen part of the
unflushed writes: today it loses them all. Its history checks, and those of
`io_world`, start a new history at a reported restart.
- All members restart at once, and `f + 1` of them, with disks intact: the group
  answers again.
- With the latest writes lost, differently on each node: all members end with one
  history, which is the surviving history of one of them. If some member never went
  down and all answered, no committed operation is lost.
- With `f` members restarting and all reachable, the round never starts, under any
  schedule tried.
- One member is gone for good and another restarts: with the operator's word the
  group answers again.
- A member that returns late with a longer history follows the group.
- A crash of any member at any step, then a restart: the round finishes.
- Every store is missing: nothing starts without the operator.
- A `VSR_DURABLE` group of three that lost two disks stays down until the operator's
  call, then goes on from the third member's history.
- A client that saw a write answered learns of the restart from its next reply, and a
  causal read for a lost position never succeeds.

**Documents.** "Replicated mode cannot recover from loss of all" in
`docs/design/model.md`, "Restart and persistence" in `docs/protocol.md`, the start
table, the reply and the reads of `docs/vsr-api.md`, `include/vsr-client.h`, the history
checks in `docs/design/testing.md`, `VSR_IO_WIRE_VERSION` and `VSR_IO_STORE_FORMAT`.

## random-io-outages: Random outages of the whole group
After: cold-start

**Change.** `iocluster` draws outages of the whole group under `VSR_REPLICATED` too, and
lost disks on more than `f` members followed by the operator's call, in both modes. Its
checks start a new history at each reported restart.

**Check.** The checks of `random-io`, `random-io-clients` and `random-io-members` hold
between restarts, and the group answers again after each outage.

## Open questions

None for the owner.
