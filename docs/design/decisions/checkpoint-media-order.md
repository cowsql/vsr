# A checkpoint is on media before its PUBLISH, and the old one goes after it

Governs: `src/checkpoint.c`, `include/vsr.h`, `include/vsr-io.h`, `src/io/snapshot.c`, `src/io/snapshot.h`, `src/io/store.c`, `src/io/store.h`

In both durability modes, whatever revision of the log a crash brings back
names a checkpoint whose files are on media:

- The core issues SNAPSHOT_SYNC for a fresh image and waits for it before
  the STORE that publishes or restores the checkpoint. By then the clients
  file, the application's image and their directory entries are on media.
- The core's DROP carries in `task.sequence` its safe store revision. From
  that revision on, the store doesn't need the snapshot. The host deletes
  the files only once that revision is on media, since until then a crash
  can bring back an older one that does.
- Under `VSR_DURABLE` the safe revision is synchronized, so the DROP is
  carried out at once. Under `VSR_REPLICATED` it is only readable. The
  snapshot module then holds the DROP, its forwarding to the caller
  included, until a write or a flush of the store covers the revision.
- No commit waits. SNAPSHOT_SYNC holds neither the application fence nor a
  STORE, the hold delays the DROP alone, and the store issues no flush for
  it beyond its write-behind cadence.

When the store will write no more (fenced, or memory-only after a write
error under CONTINUE), a held DROP can't be carried out: the media keep
naming the old checkpoint. The module completes it `OK`, deletes nothing
and doesn't forward it. The files stay for the next run. A snapshot
captured or fetched after the write error is named by no record on media,
so its DROP is carried out at once. If its unlink fails, the core's retry
finds no entry that says so: it completes `OK`, and a stray file stays.

In both modes a SNAPSHOT_SYNC that ends `RETRY` costs the image alone
(decisions/snapshot-sync-and-drop); any other non-`OK` one fences the
replica.

Why:

- In replicated mode nothing was synced. A power loss soon after a
  checkpoint could leave a log that names a checkpoint whose files never
  reached the disk, or whose old files were already deleted. Recovery is
  then `CORRUPT`, and one power loss can do it on every node.
- The host already applies a RECLAIM only as far as the media
  (decisions/freeing-floor). The DROP follows the same rule, with the
  revision the core knows and the progress the host knows.

Rejected:

- The core issuing a SYNC for each PUBLISH in replicated mode: a failed
  SYNC fences the replica, and a store that went memory-only fails every
  one. The core would also need a second, durable frontier in a mode that
  relies on none.
- Holding the DROP until everything stored so far is on media, with no
  sequence from the core: under `VSR_DURABLE` a STORE that no SYNC follows
  would hold it for ever.
- Asking the store for a flush when a DROP waits: it costs one per
  checkpoint and frees the space only a flush interval earlier.
- Keeping a held DROP outstanding in a store that writes no more: the core
  would lose a snapshot slot for good, and its STOP would never end.
- Failing that DROP: the core retries it for ever, and pauses its other
  checkpoint work each time.
- Taking a capture again after a `RETRY` of its SNAPSHOT_SYNC in replicated
  mode alone:
  the two modes would need two failure rules.
