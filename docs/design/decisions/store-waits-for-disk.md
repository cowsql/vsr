# A running store waits for its disk, and never serves from memory alone

Governs: `src/io/store.c`, `src/io/store.h`, `src/io/replica.c`, `src/io/loop.c`, `include/vsr-io.h`, `tests/unit/store.c`, `tests/unit/engine.c`

A disk that is full or fails for now makes a replica wait, not fail, in both
durability modes. A READY store makes a write, a flush, a growth, a cold read or the
load of a held transaction's clients file that failed again, with no limit on
the tries or the time, and goes on by itself when the disk works
(docs/design/io/store.md "Failed operations of a running store").

- What can pass is decided by the errno, with the classes of an open
  (decisions/an-open-waits-for-resources): a shortage, a lack of room, or a
  media error, which a short write is too. Any other errno fences the store,
  `EBADF`, `EINVAL` and `EROFS` among them.
- The delay before a try doubles from 10 ms to 1 s. The write path, the
  growth, the cold reads and the clients file have a delay each. A delay starts over once nothing of its kind that
  failed is left, so a flush that keeps failing waits longer each time though
  the writes between its tries succeed.
- The same bytes go to the same blocks, and only once the failed try
  completed.
- Nothing is dropped and nothing is served from memory alone. Past
  `write_behind_bytes` unwritten the store packs no STORE, so the core runs
  out of operations and stops taking requests.
- `vsr_io_store_status.waiting` names the errno of what the store waits for,
  the write path's first, then the growth's, the cold reads' and that of the
  library's snapshot files, and a STATUS op reports each change. A snapshot's
  file that can't be written or synced counts until one can, though the core
  makes those again (decisions/snapshot-sync-and-drop).
  `error` is the errno that fenced a store, and 0 for one that waits.
- A replica that is stopping sits out no delay: the store tries once more at
  once, and fences when that fails.

Why:

- A full disk ends when somebody makes room, and a path that flaps comes
  back. The store still holds every byte it has not written, so nothing is
  lost by waiting, while a replica that failed needs a restart and often a
  transfer from its peers.
- When every disk of a group fills at once, as equal disks do, failing would
  end the whole group.
- A replica that goes on from memory acknowledges entries that its restart
  loses. A majority of them restarting loses committed operations, and no
  status says that the group runs without its disks.
- An errno of the last class can't be waited out: the descriptor or the file
  is unusable, and only a new start helps. A file system that turned read-only
  after an aborted journal needs a check and a remount, which the descriptor
  doesn't survive.
- STOP must end. One try more costs nothing, and saves what is unwritten when
  the disk has just come back.

- A read that failed lost nothing, and the entry or the file is on this disk
  alone as far as the replica knows. A clients file is loaded from its start
  again, since the reader keeps no bytes to resume from.

Rejected:

- An option that chooses between failing and serving from memory: the first
  gives up too soon, and the second loses acknowledged entries.
- A limit on the tries: the same shortage then ends a replica that a longer
  wait would have saved.
- One delay for everything: a log with no room to grow still has slots to
  write to.
- Going on with new writes while one fails: they would fill the disk's queue
  behind an error, and `written` can't pass the failed one anyway.
- Dropping the oldest unwritten records to take new ones: the log would have
  a hole.
