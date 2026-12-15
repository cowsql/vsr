# Production readiness

The goals are in `goals.md`, and `late-votes.md` holds the test for the most
serious bug. This page holds what the goals share. Facts are from main at 96b85d2;
the core is the same as at 3085ea5, where the measurements were made.

## What this is for

vsr implements the whole protocol, but:
- a write that a client was told is committed can be lost;
- a three-node group can stop answering for good with one node down, or with full
  disks;
- a node can refuse to start after a crash;
- the I/O stack has never been tested under random faults.

After this milestone two rules hold, and a random test checks them:

1. **Every crashed node can start again**, in both durability modes, whatever the
   crash left on disk.
2. **Running out of a resource is normal.** On a shortage of memory, disk or
   network, a node stays up, does what it can, and carries on by itself once the
   shortage ends.

## Order

| Step | Goals, side by side |
| --- | --- |
| 1 | `split-docs` |
| 2 | `late-votes`, `backup-down`, `busy-loops`, `known-bugs`, `crash-safe-files` |
| 3 | `restart` |
| 4 | `store-retry` |
| 5 | `storage-step-down`, `engine-shortage` |
| 6 | `cold-start` |
| 7 | `random-io`, then `random-io-clients`, then `random-io-members` |

## What changes in the contract

- Damage found at start no longer fails the replica. A wrong option still refuses
  the start, with an error of its own.
- The store option `on_write_error` goes away.
- The status reports a replica that waits for a resource, and a group that restarted.
- The application's image is synced in `VSR_REPLICATED` too, without delaying commits.
- The executor reports how many records it took.
- View-change messages say which run of the sender they come from, and every message
  carries the restart number. The wire and log format versions rise. The project
  writes no compatibility code, so a group is upgraded all at once, and a log of the
  old format refuses to start and is left in place.

## The two durability modes

`VSR_DURABLE` flushes before a commit counts. `VSR_REPLICATED` never waits for a
flush, and is meant to lose nothing as long as at most `f` members are down or
recovering at once; `late-votes` makes that true. Beyond that a `VSR_REPLICATED`
group doesn't come back today, even with every disk intact: in a simulated group of
three, restarting two or three members at once left it stuck after 60 s, while
`VSR_DURABLE` came back each time. `cold-start` brings it back, perhaps without the
last operations before the outage.

## Settled

- **The receive stall.** Main fixed it on 2026-12-15 with one pool slab per lease
  (`decisions/lease-slabs`). That stays for now, so no goal changes the pool. Its
  memory follows `input_leases`: 17 MiB for a KV store with 256 leases of 64 KiB,
  48 MiB for SQLite with 32 leases of 1 MiB.

## Not included

TLS or any built-in authentication, planned primary handoff, retiring client
records, SQLite tuning, and the remaining open records.

## Open questions

1. **Full disks on a whole `VSR_REPLICATED` group.** Go on from memory, or stop
   answering until there is room? *Recommendation:* go on from memory, within the
   log's limits, as `store-retry` says. The price: an outage of the whole group in
   that time loses everything since the disks filled, not only the last flush
   interval.
2. **What a client sees after a cold start lost operations.** *Recommendation:*
   replies carry the restart number, so a client learns that its latest writes may
   be gone, and a causal read with a position of an earlier number gets an answer of
   its own. Today `min_op` is compared with the applied position alone
   (`src/reads.c`), so once the new history passes that position the read would
   succeed without the lost write.
3. **A `VSR_DURABLE` group that lost more than `f` disks.** It can't come back by any
   rule so far. *Recommendation:* the operator's call of `cold-start` works for it
   too, never anything automatic, since acknowledged writes may be gone.
4. **One milestone or two.** *Recommendation:* two. The first holds every goal but
   `cold-start`, and `iocluster` draws no outage of a whole `VSR_REPLICATED` group.
   The second holds `cold-start` and adds those outages.
