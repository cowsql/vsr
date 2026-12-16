# NEW and JOIN accept stray clients files, and RECOVER keeps them

Kind: gap
Affects: `src/io/store.c`, `src/io/snapshot.c`, `include/vsr-io.h`

decisions/stray-store-files has NEW and JOIN refuse a directory that holds a
`clients-<id>` or a file set aside, and has RECOVER unlink every `clients-*`
file that a whole log doesn't name. The store lists the directory only when a
log is missing or damaged under RECOVER, and when a creation starts over.
NEW and JOIN refuse a directory only through its `log`: the store refuses one
with a record. Stray `clients-*` files are neither refused nor, beside a
whole log, unlinked. A CAPTURE whose record never committed leaves one behind
for good. The status of a start that recovered a whole log counts no files
set aside. The TODO at `FILE_PROBE` in `src/io/store.c` marks the place.

To close it: have the store list the directory (`struct vsr_io_listing` in
`src/io/store.h`) in those starts too, refuse strays under NEW and JOIN, and
unlink at RECOVER every `clients-<id>` that the recovered anchor does not
name.
