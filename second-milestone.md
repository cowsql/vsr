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

## Open questions

1. **Does the second milestone fix the recorded defects too, or only build `cold-start` and
   `random-io-outages`?** *Recommendation:* fix them first. The random outages would fail on
   them, and they touch the same code.
