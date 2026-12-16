# NEW and JOIN accept stray clients files, and RECOVER keeps them

Kind: gap
Affects: `src/io/store.c`, `src/io/snapshot.c`, `include/vsr-io.h`

decisions/stray-store-files has NEW and JOIN refuse a directory that holds a
`log` or any `clients-*` file, and has RECOVER unlink every `clients-*` file
the recovered log does not name. The same record defers both until the
snapshot module lists the directory. NEW and JOIN refuse a directory only
through its `log`: the store recovers an existing log under every start mode, and
the core rejects the recovered row. Stray `clients-*` files are neither
refused nor unlinked. A CAPTURE whose record never committed leaves one
behind for good. The TODO at `FILE_PROBE` in `src/io/store.c` marks the
place.

To close it: have the snapshot module list the directory through `GETDENTS`
records (decisions/directory-listing), refuse strays under NEW and JOIN, and
unlink at RECOVER every `clients-<id>` that the recovered anchor does not
name.
