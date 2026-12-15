# SNAPSHOT_SYNC and DROP are always taken, never refused for housekeeping

Governs: `src/io/snapshot.c`, `src/io/snapshot.h`, `tests/integration/snapshots.c`
Formerly: 107, 119

- SNAPSHOT_SYNC forwards at once and syncs in parallel: an `FSYNC
  DATASYNC` of the file, through its kept slot or a transient read-only
  open, then an `FSYNC` of the directory.
- The directory is opened into a slot at the module's first poll. A failed
  open is retried once for each SNAPSHOT_SYNC that reaches its directory
  fsync: the poll re-arms it (`dir_retried`). Only the failure of that
  attempt fails the SYNC.
- A SYNC or DROP of an entry whose kept slot is being released is taken,
  not refused. A SYNC cancels a RELEASE whose CLOSE is still to issue, and
  follows one in flight. A DROP's unlink waits for it.
- A SYNC or DROP is answered `RETRY` only while another core op, or a job
  other than a RELEASE (a base load), runs on its entry, or once the
  module is closed. A DROP of an id the registry does not hold is also
  `RETRY` when no registry entry is free. A SYNC or DROP of an entry being
  written, fetched or dropped is `FAILED`, and so is a SYNC of an id the
  registry does not hold.
- A DROP of an id the registry does not hold is forwarded like any other
  and unlinks `clients-<id>`; `ENOENT` is success.
- A DROP under a served stream completes `OK` at the caller's completion,
  and unlinks after the stream's end.

Why:

- Every non-`OK` SNAPSHOT_SYNC fences the replica (`vsr.h`), `RETRY`
  included, so housekeeping must never refuse one. A transient failure of
  the directory's open (`EMFILE`, `ENFILE`, `ENOMEM`) failed every later
  SYNC, so a descriptor shortage at attach fenced the replica at its first
  checkpoint. One attempt per SYNC keeps a permanent failure from looping.
- The core retries a failed DROP forever, and after a restart it may name
  files of an earlier run that the registry never saw.
- The core must not wait on a remote reader.

Rejected:

- Refusing with `RETRY` while a RELEASE runs: it fences the replica.
- `FAILED` for an unknown id: the core would retry it forever.
- Forwarding SYNC only after the library half: the halves run in
  parallel.
- Retrying the directory's open at every poll while it fails: a lost
  directory loops forever.
- Failing SYNCs until a restart: a transient shortage fences the replica.
