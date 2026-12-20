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
  carried out at once. Under `VSR_REPLICATED` the safe revision need not
  be synchronized. If it is not on media yet, the snapshot module holds
  the DROP and its forwarding to the caller until a write or flush covers it.
- No commit waits. SNAPSHOT_SYNC holds neither the application fence nor a
  STORE, the hold delays the DROP alone, and the store issues no flush for
  it beyond its write-behind cadence.

When the store is fenced it writes no more, and a held DROP can't be carried
out: the media keep naming the old checkpoint. The module completes it `OK`,
deletes nothing and doesn't forward it. The files stay for the next run. A
snapshot captured or fetched after the fence is named by no record on media,
so its DROP is carried out at once. If its unlink fails, the core's retry
finds no entry that says so: it completes `OK`, and a stray file stays.

In both modes a SNAPSHOT_SYNC that ends `RETRY` costs the image alone
(decisions/snapshot-sync-and-drop); any other non-`OK` one fences the
replica. The DROP of that lost image is carried out at once, in both modes,
when this run captured it or transferred it in a FETCH. One that a FETCH found
already here waits like any other.

Why:

- Replicated mode doesn't necessarily sync a checkpoint's publishing STORE.
  Without ordering the image and the log, a power loss could leave a log
  that names a checkpoint whose files never
  reached the disk, or whose old files were already deleted. Recovery is
  then `CORRUPT`, and one power loss can do it on every node.
- The host already applies a RECLAIM only as far as the media
  (decisions/freeing-floor). The DROP follows the same rule, with the
  revision the core knows and the progress the host knows.

- No STORE ever named a lost image that this run made, so no revision a crash
  brings back needs it. Its DROP names the safe revision all the same, and
  holding it would keep the image's space for as long as the store's writes
  fail, perhaps for want of that space. A file found already here may be one
  that an older revision names.

Rejected:

- The core issuing a SYNC for each PUBLISH in replicated mode: there is no
  need to add a flush to routine checkpoint publication just to order DROP.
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
