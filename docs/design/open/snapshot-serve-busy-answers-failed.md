# A serve refused while the previous serve closes answers FAILED

Kind: bug
Affects: `src/io/snapshot.c`

`vsr_io_snapshots_serve` refuses a stream whose serve entry is not yet
free, which happens while the stream index's previous serve is still
closing its file. It answers `FAILED`, so the requester's FETCH fails and
rediscovers. The serve could succeed a moment later, so `RETRY` would say
what happened. The requester rediscovers either way.

To close it: answer `RETRY` when the entry is `SERVE_CLOSING`.
