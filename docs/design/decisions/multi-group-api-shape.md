# Multi-group is kept in the API's shape, not tuned

Governs: `include/vsr-io.h`, `src/io/replica.c`, `src/io/link.c`, `src/io/store.c`
Formerly: io-design 2

The same set of nodes may run several independent groups, each with its own
log, and the API keeps that shape:

- one `struct vsr_io_replica` per group on an engine, and a group lives on
  exactly one engine;
- links keyed by node and shared across groups, with the envelope's cluster
  ID as the demultiplexer;
- one store directory per group, so groups can move between disks;
- a node identity distinct from the per-cluster replica IDs. The
  application maps a cluster and replica pair to a node with
  `vsr_io_authorize`, which is trivial when replicas are numbered the same
  way in every group.

Nothing is tuned for many groups: there is no cross-group batching beyond the
per-link send coalescing, and no shared store.

Why: keeping the shape costs one object split now and would be painful to
retrofit. The expected count is a handful, probably one, so tuning for more
would be wasted work.

Rejected:

- A single-group API: the split would have to be retrofitted through every
  entry point and structure.
- Designing for thousands of groups: no deployment needs it, and it would
  add cross-group batching and shared storage with no user.
