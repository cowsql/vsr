# Contracts of the goal "Files that a crash can't leave half made"

Shapes that the goal's changes share and that no lasting document needs. They
bind while the goal runs. The design itself is in the repository:
`docs/design/decisions/log-created-aside.md`,
`docs/design/decisions/checkpoint-media-order.md` and
`docs/design/decisions/sim-crash-loses-names.md`, with the area documents.

## C1. The directory's slot (`src/io/store.h`)

`struct vsr_io_store` gains one field:

```c
uint32_t dir_slot; /* Engine file slot of the open directory, or NONE. */
```

- The store opens the directory (`store.path`, or `.` when it is empty,
  resolved against `store.dir_fd`) with `O_RDONLY | O_DIRECTORY` into this slot
  before it looks for the log. It is open whenever the store is `RECOVERING`,
  `CREATING` or `READY`.
- The snapshot module only reads the field, for the directory FSYNC of a
  SNAPSHOT_SYNC. Its own `dir_slot`, `dir_state`, `dir_retried` and directory
  file operation go away.
- `vsr_io_detach` queues the slot's clear beside the log's.

## C2. What is on media (`src/io/store.h`)

```c
/* Whether `sequence` is on media, so that no crash brings back an older
 * revision: VSR_IO_OK once it is, VSR_IO_RETRY while it is not yet, and
 * VSR_IO_FAILED when it never will be, since the store writes no more
 * (fenced, or memory-only after a write error). */
int32_t vsr_io_store_media(const struct vsr_io_store *store, uint64_t sequence);
```

- A sequence at or below the one on media (`flushed` in FDATASYNC mode,
  `written` in DSYNC mode) is `VSR_IO_OK` whatever the store's state, 0
  included.
- With `UINT64_MAX` the answer says whether the store still writes:
  `VSR_IO_RETRY` if it does, else `VSR_IO_FAILED`.

## C3. The DROP's revision (`include/vsr.h`)

`vsr_snapshot_task.sequence` of a SNAPSHOT_DROP is the core's `safe_sequence`
when it issues the op. No type changes. It stays 0 for FETCH and SNAPSHOT_SYNC.
