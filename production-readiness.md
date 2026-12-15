# Production readiness

The goals are in `goals.md`. This page holds what they share.

## What this is for

vsr implements the whole protocol, but a three-node group can stop answering
for good with one node down or with large commands, a power loss can lose a log
that was reported durable, and the I/O stack has never been tested under random
faults. After this milestone, a group keeps working through any single failure
the model allows, keeps what it promised to keep, and has a random test that
checks both.

## Order

`backup-down`, `receive-stall`, `crash-safety` and `busy-loops` are independent
and can be built side by side. `random-io` waits for them, since it would fail
on those bugs. `random-io-clients` extends `random-io`.

## What does not change

The wire format, the log format, the pool's minimum size and the public
protocol contract.

## The two durability modes

`VSR_DURABLE` flushes before a commit counts. `VSR_REPLICATED` never waits for
a flush, and relies on at most `f` members being down or recovering at once.
Beyond that a `VSR_REPLICATED` group does not come back, even with every disk
intact: a recovering member needs `n - f` answers from others that are NORMAL.
In a simulated group of three, restarting two or three members at once left it
stuck after 60 s; under `VSR_DURABLE` it came back each time. This is the
protocol's rule (`docs/protocol.md`), not a bug, and the milestone keeps it.

## Not included

TLS or any built-in authentication, planned primary handoff, retiring client
records, SQLite tuning, and the remaining open records.

## Open questions

1. Add a goal for healthy replicas that shut themselves down? Five open
   records let a replica fence itself although its disk and its peers are fine:
   `store-slot-fail-transient-holds`, `store-growth-failure-fences`,
   `store-restore-drops-admissions`, `engine-file-slots-undercounted` and
   `client-load-checked-against-safe-commit`. Recommended: yes, before
   `random-io`, which is likely to run into them.
2. Should a catch-up that is making progress still start a view change once
   `view_timeout_ns` passes (`open/catchup-election-timeout`)? Today one slow
   replica can interrupt a healthy primary. Recommended: no, renew the timer on
   progress, as part of `busy-loops`.
