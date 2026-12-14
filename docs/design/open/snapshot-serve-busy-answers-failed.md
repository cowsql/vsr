# A serve refused while the previous serve finishes answers FAILED

Kind: bug
Affects: `src/io/snapshot.c`

The serve entries are indexed by stream index. `vsr_io_snapshots_serve`
refuses a stream whose serve entry is not yet free, which happens when
the stream index's previous stream has ended but its serve has not
finished: it is still closing its file (`SERVE_CLOSING`), or its open,
issued before the end, has not completed (`SERVE_OPENING` with `ended`
set). It answers `FAILED`, so the requester's FETCH fails and
rediscovers. The serve could succeed a moment later, so `RETRY` would say
what happened. The requester rediscovers either way.

To close it: answer `RETRY` when the entry's stream has ended (`ended`
set).
