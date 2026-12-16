# SNAPSHOT_SYNC and DROP are always taken, and a SYNC that ends RETRY costs the image

Governs: `src/checkpoint.c`, `src/core.c`, `include/vsr.h`, `src/io/snapshot.c`, `src/io/snapshot.h`, `tests/integration/snapshots.c`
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
- The library's half ends `RETRY` when the open, the `FSYNC` of the file or
  that of the directory fails with an errno that can pass
  (decisions/an-open-waits-for-resources), and `FAILED` otherwise. The
  application may answer `RETRY` for its own. A half that failed for good wins.
- A SNAPSHOT_SYNC that ends `RETRY`, in either half, says that the image is
  not on media and never will be. The core never syncs or names it: it drops
  it and takes another. A capture is made again after `retry_ns`; an adoption
  ends as one whose FETCH failed. Every other non-`OK` SNAPSHOT_SYNC fences
  the replica.
- The DROP of such a lost image is issued as soon as no checkpoint job runs,
  before the delay of the next capture. It is issued also while the epoch
  guard holds back the others, and when a promoted witness's anchor names the
  same snapshot. Until it completes, no adoption takes that ID. The library
  carries it out without waiting for the media
  (decisions/checkpoint-media-order).
- A DROP under a served stream completes `OK` at the caller's completion,
  and unlinks after the stream's end.

Why:

- A disk that is full or fails for now passes, and nothing depends on an
  image that was never published, so fencing the replica for one gives up a
  vote for nothing.
- After an fsync that failed, the system has dropped the pages it couldn't
  write. A later fsync of the same file can succeed without them, so only a
  new image can be proved to be on media.
- The DROP comes first because a full disk may have no room for a second
  image beside the lost one. A handoff ends, and lifts its guard, only once
  its member has adopted a snapshot, perhaps the very one that was lost.
- Every refused SYNC costs a whole capture or fetch, so housekeeping must
  never refuse one. The directory is open before the store is `READY`, so
  no shortage of descriptors at a checkpoint can fail one there.
- The core retries a failed DROP forever, and after a restart it may name
  files of an earlier run that the registry never saw.
- The core must not wait on a remote reader.

Rejected:

- Syncing the same image again after a `RETRY`: a second fsync that succeeds
  proves nothing about what the first one lost.
- Refusing with `RETRY` while a RELEASE runs: it throws away a good image.
- Refusing a DROP with `RETRY` until its revision is on media: the core
  pauses its checkpoint work for `retry_ns` after each.
- `FAILED` for an unknown id: the core would retry it forever.
- Forwarding SYNC only after the library half: the halves run in
  parallel.
- Opening the directory in the snapshot module: a failed open needed a
  retry at each SYNC, or a shortage at attach cost the replica its first
  checkpoint.
