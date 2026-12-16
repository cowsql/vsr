# late-votes: shapes and schedules the changes share

The design is in the repository: `docs/protocol.md` "Preparation and view
change" and "Messages from before a crash", `docs/design/core/transition.md`
(invariant 14, "The view-change round") and
`docs/design/decisions/votes-confirmed-in-rounds.md`. This file holds what no
lasting document needs.

## Messages

| Message | `number` | Body | On the wire |
| --- | --- | --- | --- |
| `VSR_MSG_START_VIEW_CHANGE` | 0 | `struct vsr_nonce` of the sender | NONCE, as READ_PROBE |
| `VSR_MSG_DO_VIEW_CHANGE` | `state->log_end - 1` | `struct vsr_recovery`: `nonce` is the primary's, `state` the offer, never NULL | as RECOVERY_RESPONSE with a state |
| `VSR_MSG_START_VIEW` | unchanged | unchanged | unchanged |

- A nonce is valid as `nonce()` in `src/validate.c` says. A DO_VIEW_CHANGE
  without a state is `VSR_EINVAL`.
- The run that calls is `nonce.incarnation` of its START_VIEW_CHANGE. The run
  that votes is `state->revision.incarnation` of its DO_VIEW_CHANGE.
- `VSR_IO_WIRE_VERSION` becomes 2. `VSR_IO_STORE_FORMAT` stays 1: the fix stores
  nothing. There is no compatibility code.

## Test helper

In `tests/lib/memory_cluster.h`:

```c
/* The disk of a crashed node is lost: its store and its snapshots are empty
 * at the next restart, synced or not. The cluster's record of what the node
 * applied and committed stays, so the oracles still compare it. */
void mem_node_lose_disk(struct mem_node *node);
```

It is called between `mem_node_crash` and `mem_node_restart`, and aborts on a
live node.

## The three-member schedule

`production-readiness.md`, beside this file, "The test for late-votes", holds it
as a program. Its last request aborts in the history check on the old core.

## Five-member schedules

Members 1 to 5, f = 2, q = 3, all full. P = 1 leads view 0, N = 2 leads view 1,
X = 3, Y = 4, Z = 5. A recovery needs three NORMAL answers. "Loses its state"
is a crash under `VSR_REPLICATED`, and a crash with `mem_node_lose_disk` under
`VSR_DURABLE`. Every message of view 1 is held until a step delivers it.

**A. The new primary doesn't know that a voter restarted.** This is what a check
made only by the new primary, from the restarts it has seen, gets wrong.

1. P commits ten writes everywhere. N alone times out into view 1.
2. Y gets N's call, enters view 1 and calls. Y loses its state and recovers into
   view 0 from P, X and Z.
3. X gets N's call and Y's old call, enters view 1 and votes. X loses its state
   and recovers into view 0 from P, Y and Z.
4. The eleventh write, PRECIOUS, reaches X and Z only. P commits it with them and
   answers OK.
5. P is cut off. Y gets N's call and X's old call, and votes. N gets the old
   calls and X's old vote, then Y's call and vote. Nothing reaches X or Z.
   On the old core N now leads view 1 without PRECIOUS.
6. Everything that is held, and everything later among N, X, Y and Z, is
   delivered. One of them leads, the eleventh entry is PRECIOUS on all four, and
   a new write commits after it.

**B. A vote in the round, from a run that didn't call.** This is what a nonce
without the check of the run gets wrong.

1. As A, steps 1 and 2.
2. X gets N's call, enters view 1 and calls. N gets the calls of X and of Y's
   earlier run, and starts a round. X gets the round's call and Y's old call, and
   votes in the round. X loses its state and recovers into view 0 from P, Y and
   Z.
3. As A, step 4.
4. P is cut off. Y's later run gets the round's call and X's old call, and
   votes in that round. N gets X's vote and Y's vote, but not yet the new call
   of Y. N must not select.
5. As A, step 6.

## A member that voted in the next epoch comes back through the old one

Members 1 to 5, f = 2, q = 3, all full, and an epoch 1 of the same five members.
P = 1 leads view 0 of each epoch, Q = 2 leads view 1 of each, A = 3, C = 4,
D = 5. "Loses its state" is as above.

1. P proposes the RECONFIGURE at op B. P, Q and A prepare it; C and D get no
   message about it yet. P commits it. P and A enter epoch 1 and are NORMAL
   there. Every message of epoch 1 to Q, C and D is held, NEW_EPOCH and
   START_EPOCH too, and P is cut off from them in epoch 0.
2. P proposes a write W at B + 1 in epoch 1. A prepares it. A's PREPARE_OK is
   held.
3. A loses its state and restarts with the seed of epoch 0. Nothing of epoch 1
   reaches it.
4. Q, C and D time out and elect Q in view 1 of epoch 0. Its log ends in the
   RECONFIGURE, inherited and uncommitted. Hold their PREPARE_OKs. A gets the
   answers of Q, C and D to its RECOVERY.
   On the old core A is now NORMAL in epoch 0.
5. Release the PREPARE_OKs: the boundary commits in view 1. On the old core A
   installs epoch 1 directly, without W.
6. C enters epoch 1, gets W from P and acknowledges it. P gets A's old
   PREPARE_OK and C's, commits W and answers OK.
7. P is cut off from everyone, and C's messages are held. A, Q and D run on. On
   the old core they elect Q in view 1 of epoch 1 without W, and the next write
   takes its place.
8. C's messages are released. One of A, Q, C and D leads epoch 1, W is at
   B + 1 on all four, A is NORMAL, and a new write commits after it.

The primary of a view holds an entry before it sends it, so W never needs A's
second run. With the fix A isn't NORMAL in epoch 0 after step 4, and after step 5
it recovers in epoch 1 from three others.
