# The capture writer reads file-only records through the current base slot

Kind: gap
Affects: `src/io/snapshot.c`, `src/io/store.h`

A record only the base file holds (sequence 0 in the table snapshot) is
read through `store.base_slot` as it is when the READ is issued. The
offset comes from the base of the moment the table snapshot was taken. A
PUBLISH or RESTORE packed during the capture would therefore point the
read at another file, and the capture would fail `CORRUPT`, latched. The
core's checkpoint stages never overlap a capture with a base change, so
this does not happen today.

To close it: keep the capture's base entry open, and read through that
entry's own file slot.
