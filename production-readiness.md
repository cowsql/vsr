# Production readiness

The goals are in `goals.md`. This page holds what they share. Facts are from main at
96b85d2; the core is the same as at 3085ea5, where the measurements were made.

## What this is for

vsr implements the whole protocol, but:
- a write that a client was told is committed can be lost;
- a three-node group can stop answering for good with one node down, or with full
  disks;
- a node can refuse to start after a crash;
- the I/O stack has never been tested under random faults.

Two rules of the owner's guide every goal:

1. **Every crashed node can start again**, in both durability modes, whatever the
   crash left on disk. The modes differ only in what they promise about data and in
   how many failures a group survives.
2. **Running out of a resource is normal.** On a shortage of memory, disk or
   network, a node stays up, does what it can, and carries on by itself once the
   shortage ends.

A second milestone follows, for a `VSR_REPLICATED` group whose nodes were all down at
once. Until then such a group stays down, as it does today: in a simulated group of
three, restarting two or three members at once left it stuck after 60 s with every disk
intact, while `VSR_DURABLE` came back each time.

## Order

| Step | Goals, side by side |
| --- | --- |
| 1 | `split-docs` |
| 2 | `late-votes`, `backup-down`, `busy-loops`, `known-bugs`, `crash-safe-files` |
| 3 | `restart` |
| 4 | `store-retry` |
| 5 | `storage-step-down`, `engine-shortage` |
| 6 | `random-io`, then `random-io-clients`, then `random-io-members` |

## What changes in the contract

- Damage found at start no longer fails the replica. A wrong option still refuses
  the start, with an error of its own.
- The store option `on_write_error` goes away.
- The status reports a replica that waits for a resource.
- The application's image is synced in `VSR_REPLICATED` too, without delaying commits.
- The executor reports how many records it took.
- View-change messages say which run of the sender they come from, so the wire version
  rises. The log format's rises if that fix stores anything. The project writes no
  compatibility code: a group is upgraded all at once, and a log of the old format
  refuses to start and is left in place.

## Settled by the owner

- **The receive stall.** Main fixed it on 2026-12-15 with one pool slab per lease
  (`decisions/lease-slabs`). That stays for now, so no goal changes the pool.
- **Full disks.** Writes stop until there is room, in both modes. A
  `VSR_REPLICATED` group doesn't go on from memory alone.
- **After a restart that lost writes** (second milestone), clients are told.
- **A `VSR_DURABLE` group that lost more than `f` disks** (second milestone) goes on only
  on an operator's word.

## Not included

TLS or any built-in authentication, planned primary handoff, retiring client
records, SQLite tuning, and the remaining open records.

## Open questions

None.
