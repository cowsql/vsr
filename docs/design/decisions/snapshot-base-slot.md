# The snapshot module owns the store's base_slot and the file slots it keeps open

Governs: `src/io/snapshot.c`, `src/io/snapshot.h`, `src/io/store.c`, `src/io/store.h`
Formerly: 106, 117

- After the store's init sets it to -1, the snapshot module alone sets
  `store.base_slot`, at every poll and after a base load. It names the
  open file of the registry entry whose id is `store.client_base_id`. It
  is -1 when that entry has no open file or runs its DROP or DISCARD job,
  and no store cold read (`cold_active`) is in flight. The start of the
  base's DROP job, and closing the module, set it to -1.
- A recovery load's merge applies in `base_end`, so the anchor is the base
  at once.
- The module keeps open the directory, the base, the latest capture, and
  the pending base: a file loaded for a held RESTORE or PUBLISH, until the
  store packs it.
- It closes every other kept slot with a RELEASE job, while no store cold
  read is in flight. The capture writer's own cold read is not counted
  (open/snapshot-capture-reads-current-base-slot).
- A DROP of an entry with a kept slot waits for the same: the poll starts
  its job, which closes the slot and unlinks the file, only while no store
  cold read is in flight.
- `base_track` starts no RELEASE of a kept slot while a core op is in
  progress on its entry. The slot is released at the first poll after the
  op completes.

Why:

- The store only reads through the slot (decisions/base-files) and cannot
  know which file backs which id.
- A loaded file the store could not pack at once (write-behind, or the
  written floor) was otherwise closed as neither base nor latest capture,
  leaving the new base unreadable.
- A slot switched under an in-flight cold read is safe, since the request
  holds its file; a slot closed under one could be reused before the read
  completes.
- A read and a CLOSE in one submission are not ordered. `base_slot` is
  therefore -1 from the start of the base's DROP job, not from its CLOSE's
  completion.
- The settles of CAPTURE and SYNC wait for their entry's job to end, and a
  RELEASE's completion settles nothing. A caller that answered while a
  RELEASE's CLOSE was out left its op uncompleted forever: a CAPTURE whose
  file failed after its creation kept the application fence and the
  writer's capture slot for good, and a SYNC of a file that stopped being
  the latest capture hung.

Rejected:

- Setting `base_slot` in the load's completion: wrong until the held
  transaction packs.
- The store tracking file slots: it cannot know which file backs which id.
- Checking for a cold read when a DROP's CLOSE is prepared: the store's
  prepare issues its next read first, so the DROP could wait forever.
- Settling ops from a RELEASE's completion: every job end would need to
  know every op's settle.
- Refusing the op while a RELEASE runs: a `RETRY` fences a SYNC.
