# A short superblock write counts as complete

Kind: bug
Affects: `src/io/store.c`

decisions/no-split-writes makes a short write a write error, for the
superblock as for a record. `write_done` treats a record write so: a
result other than the write's length goes to `write_error`. But
`superblock_done` checks only for a negative result. A short superblock
write, at creation (both copies in one write) or later (one block), is
taken as complete.

What follows from it:

- `superblock_floor` rises to the floor the write carried, though the
  block on disk may be torn.
- Slots freed before the write become `FREE` (DSYNC) or `FLUSHING`
  (FDATASYNC), so a slot can be reused while the newest superblock on
  disk is torn and the other copy names an older start segment.
- A growth counts the new slot.

The kernel doesn't shorten a one-block write to a preallocated file in
practice, so no test shows it, and none drives one.

To close it: in `superblock_done`, treat a result other than the
superblock write's length as `write_error(store, -EIO)`, as `write_done`
does, and add a unit case with a short superblock completion.
