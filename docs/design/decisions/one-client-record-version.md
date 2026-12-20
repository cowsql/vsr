# The client table keeps one completed record per client, and an older load completes RETRY

Governs: `src/io/store.c`, `src/io/store.h`, `src/io/engine.h`, `src/io/loop.c`, `tests/unit/engine.c`, `tests/unit/store.c`
Formerly: 47, 51, 79

The client table keeps one completed-record version per client.

- Within one core update the engine routes every LOAD before any STORE.
  So a CLIENT or REQUEST load, which names the core's `stored_sequence`,
  is normally answered with `readable` equal to the sequence it names.
- A CLIENT load that still names a sequence older than the client's
  current record (a STORE completion the core hasn't consumed yet)
  completes `RETRY`. A REQUEST load instead walks the retained entry's
  `previous` links back to the entry at its sequence.
- The retained index is rebuilt in place, so a load whose revision a
  later change rewrote also completes `RETRY`. That is a CLIENT load
  naming a sequence older than the latest RESTORE, or a REQUEST load one
  older than the latest TRUNCATE, TRIM or RESTORE.

Every OK LOAD completion, an empty one included, carries an engine lease
holding the `vsr_loaded` graph.

- A load's slab reference belongs to the lease: the engine drops it at
  RELEASE, and the store takes no part.
- A load resolves its records against the indexes when it is accepted. A
  CLIENT load answered from the base file is resolved again when its read
  is issued: a PUBLISH or RESTORE packed while it queued may have moved
  the record.
- It waits in a FIFO queue when no lease or no slab is free, while a cold
  read is in flight (one at a time), or, when it must be read cold, until
  its first record's write completed.

Why:

- The core names its `stored_sequence` in these loads, and on RETRY it
  resets the route and reloads without fencing (`load_route` and
  `route_load_complete` in `src/protocol.c`). One version is then enough.
- The engine turns one shape of completion into COMPLETE.
- An older revision's answer can't be derived after a TRUNCATE, TRIM or
  RESTORE, because the retained index is rebuilt in place.

Rejected:

- Full history per client.
- A second version per client: the current record and the one it
  replaced, a load older than both failing as an invariant. The core
  issues these loads at its stored sequence, which trails the readable one
  by at most one poll, and replaces a client's record at most once per
  poll. Routing loads before stores makes the second version unneeded.
- FAILED as an invariant for an older load: the core fences on FAILED, and
  RETRY lets it reload at its newer stored sequence.
- A lease only for nonempty results: two shapes of completion.
- Per-client change stamps: the RESTORE, TRUNCATE and TRIM sequences
  already tell when an older answer is lost.
