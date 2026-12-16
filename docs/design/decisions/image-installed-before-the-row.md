# The engine installs the recovered checkpoint before it answers the RECOVERY load

Governs: `src/io/loop.c`, `src/io/store.c`, `src/io/store.h`, `include/vsr-io.h`, `tests/integration/snapshots.c`

Under `VSR_START_RECOVER` the engine forwards the `SNAPSHOT_INSTALL` of the
recovered checkpoint while the RECOVERY load is still open. `OK` lets the
open go on, and the engine answers the core's own INSTALL of it. `CORRUPT` or
`NOT_FOUND` sets the log aside (decisions/damage-is-a-lost-disk). Any other
status is kept and given to the core's INSTALL.
docs/design/io/store-open.md "The application's image" has the details.

Why:

- Only the application can tell that its image is missing or damaged, and it
  tells by the INSTALL. By the time the core issues one it has taken over the
  log's row, and can't go back to an empty store.
- Before the load is answered, a bad image is one more kind of damage, on
  the same path as a bad log.
- The application sees the same operations as before: one INSTALL of the
  checkpoint, before any APPLY.
- The INSTALL comes before the clients file is loaded and before the store
  writes anything, so a log set aside for its image is untouched.

Rejected:

- Fencing on the INSTALL and leaving a mark for the next start: the node
  needs a second start, and the mark is one more file to lose.
- A core that drops its state and recovers again after a failed INSTALL:
  every part of it would need a way back to an empty store.
- Restarting the core inside the engine under a new incarnation: the
  incarnation is the caller's, and its peers may have heard the first one.
- A call that asks the application which images it holds: it could answer
  for a missing image, not for a damaged one.
- Two INSTALLs, the engine's and the core's: restoring an image can take
  long, and the second one changes nothing.
