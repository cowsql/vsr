# No public atomic-publish helper

Kind: gap
Affects: `include/vsr-io.h`, `src/io/snapshot.c`

The engine publishes a fetched clients file in two steps
(`src/io/snapshot.c`). The fetch writes `clients-<id>.tmp`, closes it and
renames it to `clients-<id>`. The SNAPSHOT_SYNC the core issues for that
snapshot then fdatasyncs the file and fsyncs the directory. An application
that wants the same for its own files must build the sequence again from
submission records, because the engine's sequence is not public. It stays
private until a need appears (decisions/helpers-deferred).

A public helper in `include/vsr-io.h` that plans the same sequence of
records for the caller's driver would close this, once an application
asks for one.
