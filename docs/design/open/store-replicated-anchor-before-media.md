# Replicated mode drops the old anchor's file before PUBLISH is on media

Kind: bug
Affects: `src/checkpoint.c`, `src/io/snapshot.c`

In replicated mode, the core's `safe_sequence` is the stored sequence, not
the flushed one. The core moves its published anchor once the PUBLISH is
stored (`publication_poll`), and its DROP step may then drop the previous
anchor, whose clients file `src/io/snapshot.c` unlinks. A power loss
before the PUBLISH record reaches the media recovers the previous anchor,
whose file is gone: the RECOVERY load ends `CORRUPT` rather than
returning an older row. A process crash keeps the page cache, so only a
machine crash within `flush_interval_ns` of the PUBLISH reaches it.

To close it: have the core keep the previous anchor's file until the
PUBLISH is on media.
