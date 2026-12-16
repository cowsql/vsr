# SNAPSHOT_SYNC and DROP are always taken, never refused for housekeeping

Governs: `src/io/snapshot.c`, `src/io/snapshot.h`, `tests/integration/snapshots.c`
Formerly: 107, 119

- SNAPSHOT_SYNC forwards at once and syncs in parallel: an `FSYNC
  DATASYNC` of the file, through its kept slot or a transient read-only
  open, then an `FSYNC` of the directory through the store's slot
  (decisions/log-created-aside).
- A SYNC or DROP of an entry whose kept slot is being released is taken,
  not refused. A SYNC cancels a RELEASE whose CLOSE is still to issue, and
  follows one in flight. A DROP's unlink waits for it.
- A SYNC or DROP is answered `RETRY` only while another core op, or a job
  other than a RELEASE (a base load), runs on its entry, or once the
  module is closed. A DROP of an id the registry does not hold is also
  `RETRY` when no registry entry is free. A SYNC or DROP of an entry being
  written, fetched or dropped is `FAILED`, and so is a SYNC of an id the
  registry does not hold.
- A DROP is taken at once and forwarded once the revision it names is on
  media (decisions/checkpoint-media-order).
- A DROP of an id the registry does not hold is handled like any other and
  unlinks `clients-<id>`; `ENOENT` is success.
- A DROP under a served stream completes `OK` at the caller's completion,
  and unlinks after the stream's end.

Why:

- Every non-`OK` SNAPSHOT_SYNC fences the replica (`vsr.h`), `RETRY`
  included, so housekeeping must never refuse one. The directory is open
  before the store is `READY`, so no shortage of descriptors at a
  checkpoint can fail one there.
- The core retries a failed DROP forever, and after a restart it may name
  files of an earlier run that the registry never saw.
- The core must not wait on a remote reader.

Rejected:

- Refusing with `RETRY` while a RELEASE runs: it fences the replica.
- Refusing a DROP with `RETRY` until its revision is on media: the core
  pauses its checkpoint work for `retry_ns` after each.
- `FAILED` for an unknown id: the core would retry it forever.
- Forwarding SYNC only after the library half: the halves run in
  parallel.
- Opening the directory in the snapshot module: a failed open needed a
  retry at each SYNC, or a shortage at attach fenced the replica at its
  first checkpoint.
