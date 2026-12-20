> Ended on 2026-12-20: the first two goals landed, `cold-start` and `random-io-outages` were
> cancelled. See `paper-alignment.md`. Nothing below "Notes for cold-start" holds any more.

# The second milestone: come back from any crash

The text of the offer. Its goals are in `goals.md`. Facts are from main at `a305d340`.

## What this is for

The first milestone made a node survive crashes and shortages. Two gaps are left against the
owner's rule that a crashed node can always start again:

- recorded defects leave a healthy or restarted member failed or stuck for good;
- a `VSR_REPLICATED` group whose nodes were all down at once never comes back, even with
  every disk intact.

## Order

| Step | Goal | Why there |
| --- | --- | --- |
| 1 | `healthy-members` | its first defect, `recovery-refuses-lower-view`, is in the recovery that `cold-start` builds on |
| 2 | `group-changes` | it edits the same files, `src/transition.c` and `src/epochs.c` |
| 3 | `cold-start` | it may use a new epoch as the restart number, so epochs must work first |
| 4 | `random-io-outages` | it tests the other three |

They run one after the other, so one goal at a time uses the owner's machine.

## Settled by the owner

- The recorded defects are fixed first, then the whole-group outage.
- A replicated group comes back by itself from the best copy that survived.
- Clients are told that the latest writes may be gone: every reply carries a restart number.
- A durable group that lost more than `f` disks goes on only on an operator's word.
- Tests: no campaigns, two jobs at low priority. `CODING.md` has the limits.

## Not included

- `store-short-witness-waits`: with two full members and a witness, the group stops once the
  witness's log is full, if one full member stays away that long. What would close it
  weakens a promise about stored data, so it needs a design of its own.
- `transfer-checkpoints-unbounded`, `link-teardown-refused` and
  `store-buffered-recovery-trusts-page-cache`, read in the code or met only with made-up
  kernel refusals.
- TLS or any built-in authentication, planned primary handoff, retiring client records,
  SQLite tuning, and the other open records.

## Notes for cold-start

The rules of the round, part of the goal.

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
  members flush it before they go on: the one time this mode holds up its work for a flush. A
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

**Documents.** "Replicated mode cannot recover from loss of all" in
`docs/design/model.md`, "Restart and persistence" in `docs/protocol.md`, the start
table, the reply and the reads of `docs/vsr-api.md`, `include/vsr-client.h`, the history
checks in `docs/design/testing.md`, `VSR_IO_WIRE_VERSION` and `VSR_IO_STORE_FORMAT`.
