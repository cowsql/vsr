# A crash while the log is created leaves a log recovery calls CORRUPT

Kind: gap
Affects: `src/io/store.c`, `src/io/snapshot.c`

The store creates the log in place. It creates the file, allocates it, and
writes the superblocks and the first segment header. In FDATASYNC mode it
then flushes before it reports READY. A crash before that point can leave
a `log` without a valid superblock, and the next open reports `CORRUPT`
rather than `NOT_FOUND`.

Nothing fsyncs the directory after the create either. The snapshot module
fsyncs the directory only for a clients file's SYNC. Until the first
capture's SYNC, a machine crash can lose the log's directory entry, and
with it every SYNC that completed OK.

To close it: create the log under a temporary name, flush it, rename it to
`log` and fsync the directory before the RECOVERY load's `NOT_FOUND`.
Either the store or the snapshot module could own the directory fsync.
