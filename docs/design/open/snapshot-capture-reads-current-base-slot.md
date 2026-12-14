# The capture writer reads file-only records through the current base slot

Kind: gap
Affects: `src/io/snapshot.c`, `src/io/store.h`

A record only the base file holds (sequence 0 in the table snapshot) is
read through `store.base_slot` as it is when the READ is issued. The
offset comes from the base of the moment the table snapshot was taken. A
PUBLISH or RESTORE packed during the capture would therefore point the
read at another file, and the capture would fail `CORRUPT`, latched, or
`FAILED` when no base slot is open. `base_track` also counts only the
store's cold read (`cold_active`) when it keeps a slot from being
released: the old base's slot could be closed while the writer's read
through it is in flight. The core runs one checkpoint stage at a time
(`checkpoint->stage` in `src/checkpoint.c`), so a capture never overlaps a
base change and this does not happen today.

To close it: keep the capture's base entry open, and read through that
entry's own file slot.
