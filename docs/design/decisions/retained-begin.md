# retained_begin is log_begin as of the applied RECLAIM revision

Governs: `src/io/store.c`
Formerly: 81

`retained_begin`, the first op the current ring can still hold, is
`log_begin` as of the RECLAIM revision itself, as far as that revision
applies. A RECLAIM applies only up to the sequence on media
(decisions/freeing-floor), so the revision used is the smaller of the two
(`reclaimed`). The store reads it from its history of trims: the newest
event at or below that revision. A RESTORE whose base leaves a gap
before the old log moves its ring ops to the versions table for old revisions,
resets `retained_begin` to the new log's beginning and clears the trim
history.

When the trim history is full, its newest event merges into the new one.
The merged event reports the older begin in between, so the store retains
more, never less.

Why: revisions below the RECLAIM argument are never named again. Merging
keeps the history advancing while reporting a begin no later than the
true one.

Rejected:

- `log_begin` as of the revision before the RECLAIM argument: that keeps
  ops of a revision no load can name.
- Stalling `retained_begin` while the history is full: the ring would keep
  ops no revision names.
