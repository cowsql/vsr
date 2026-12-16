# Damage found at a start is a lost disk: the log is set aside

Governs: `src/io/store.c`, `src/io/store.h`, `include/vsr-io.h`, `tests/unit/store.c`, `tests/integration/crash_points.c`

Under `VSR_START_RECOVER`, in both durability modes, a log that can't be
recovered whole is renamed out of the way with its clients files, and the
RECOVERY load completes `NOT_FOUND`. The core recovers from its peers as
after a lost disk. docs/design/io/store-open.md says what damage is and how a
log is set aside.

- `NOT_FOUND` comes only after the renames are on media, and before the
  core has heard anything else of the log.
- The names carry a random 64-bit suffix. Nothing set aside is written,
  renamed or unlinked again, however many there are.
- A damaged clients file or application image takes the whole log with it.
- NEW and JOIN set nothing aside: the load completes `CORRUPT`.
- A set-aside log is one of the `f` losses that a group survives
  (docs/design/model.md "Assumptions").

Why:

- A damaged log failed every later start, so the node never came back
  without an operator, though its peers hold all it needs.
- The replica's promises are in the log that is gone. A quorum recovery is
  what lets a replica without them vote again, so damage takes that path
  and no shorter one.
- A checkpoint covers entries the log no longer has. Without its clients
  file or its image there is nothing to replay the rest on.
- The files are kept because the store can't know that they are worthless:
  for a group of one they are the only copy.
- A random suffix needs no search for a free name, and holds across crashes
  and any number of damaged logs.

Rejected:

- Repairing a log in place, or keeping its valid prefix: in durable mode the
  replica would forget promises it made.
- Fetching a clients file or an image again and keeping the log: a second
  way of recovering, for a case the first one covers.
- Removing the damaged log, or the oldest one when room is short: it
  destroys what may be the only copy.
- Renaming to a counter or a time: the store has no calendar clock, and a
  counter needs a listing and a rule for gaps.
- Setting a log aside after the core has read its row: the core would have
  to forget its view, its log and what it sent.
- Leaving it to the application: every one would write the same renames.
