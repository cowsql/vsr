# An OK CAPTURE or FETCH completion carries an engine lease over a deep copy of the checkpoint

Governs: `src/io/snapshot.c`, `src/io/snapshot.h`, `src/io/codec.h`, `src/io/replica.c`
Formerly: 105

- An `OK` SNAPSHOT_CAPTURE or SNAPSHOT_FETCH completion carries an engine
  lease. Its region holds a deep copy of the caller's checkpoint: the
  checkpoint, its epoch and memberships, and the manifest as one span.
- The lease is reserved when the module takes the op. When none is free,
  the op completes `RETRY` at once.
- The caller's checkpoint is copied into the lease when the caller
  completes, so the engine may release the caller's lease at once. A
  caller's `OK` with no checkpoint, a checkpoint of another id, or one
  that does not fit counts as `FAILED`.
- Every other outcome releases the reserved lease.
- The engine sizes its lease regions to the largest of
  `vsr_io_codec_message_region`, `vsr_io_codec_load_region` and
  `vsr_io_snapshots_region_bytes`, the size of such a copy
  (`replica_plan` in `src/io/replica.c`).

Why: `vsr.h` requires a nonzero lease covering the whole graph of non-NULL
event data. The core keeps the checkpoint by shallow copy until it drops it
(`retain_slot`), so a module-wide copy was overwritten by the next capture,
and a lease-less event would be refused.

Rejected:

- One result copy per op type in the module: overwritten by the next op,
  and it has no lease.
- Allocating the lease at the caller's completion: the caller's bytes are
  valid only during that call, and there is nowhere to wait.
