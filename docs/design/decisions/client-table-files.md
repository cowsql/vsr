# Each checkpoint's client table is a file of its own, `clients-<id>`

Governs: `src/io/snapshot.c`, `src/io/snapshot.h`, `src/io/store.c`
Formerly: io-design 17

The client table a checkpoint captures is written to its own file,
`clients-<id>` in the replica's directory, named by the snapshot id. The
log keeps no live copy of a captured table. The snapshot module creates,
syncs, serves, fetches and unlinks these files as the library half of the
joint snapshot ops, and the engine generates the id
(decisions/joint-snapshot-ops, which also gives the file's format).

Why: A live record inside the log's ring would pin its segment slot for
as long as the checkpoint lives. A file is the natural unit for a table
that is captured, synced, fetched and dropped with its checkpoint.

Rejected: A metadata area inside the log file: it pins log space for the
checkpoint's life.
