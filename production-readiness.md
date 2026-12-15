# Production readiness

The goals are in `goals.md`. This page holds what they share.

## What this is for

vsr implements the whole protocol, but a three-node group can stop answering
for good with one node down, with large commands or with full disks, and a node
can refuse to start after a crash. The I/O stack has never been tested under
random faults. After this milestone two rules hold, and a random test checks
them:

1. **Every crashed node can start again**, in both durability modes, whatever
   the crash left on disk.
2. **Running out of a resource is normal.** On a shortage of memory, disk or
   network, a node stays up, does what it can, and carries on by itself once the
   shortage ends.

## Order

`backup-down`, `receive-stall`, `restart` and `busy-loops` can be built side by
side. `storage-trouble` waits for `backup-down` and `restart`, and
`engine-shortage` for `receive-stall`: they change the same code. `random-io`
waits for all six, since it would fail on those bugs. `random-io-clients`
extends it.

## What changes in the contract

- Damage found at start no longer fails the replica.
- The store option `on_write_error` goes away.
- The status reports a replica that is waiting for a resource.

The wire format, the log format and the pool's minimum size stay.

## The two durability modes

`VSR_DURABLE` flushes before a commit counts. `VSR_REPLICATED` never waits for
a flush, and relies on at most `f` members being down or recovering at once.
Beyond that a `VSR_REPLICATED` group does not come back, even with every disk
intact: a recovering member needs `n - f` answers from others that are NORMAL.
In a simulated group of three, restarting two or three members at once left it
stuck after 60 s; under `VSR_DURABLE` it came back each time. Today this is the
protocol's rule (`docs/protocol.md`), not a bug.

## Not included

TLS or any built-in authentication, planned primary handoff, retiring client
records, SQLite tuning, and the remaining open records.

## Open questions

1. Should a `VSR_REPLICATED` group come back after more than `f` members went
   down at once? Recommended: yes, as its own goal. Once every member is back
   and none is NORMAL, they compare what their disks kept and continue from the
   most complete history. Operations committed shortly before the outage may be
   lost, and the status must say so. If a member never returns, an operator has
   to say so before the others go on without it.
