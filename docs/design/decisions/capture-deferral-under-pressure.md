# A capture without its resource baseline is deferred, not held pending

Governs: `src/checkpoint.c`

Capture hints are optional maintenance. Before it starts or emits CAPTURE,
the checkpoint module checks a baseline of free leases and payload bytes:
enough to admit the next maximal command beside the new checkpoint's
manifest. When the baseline is missing, the module releases at most one
cached log entry, and only one that is applied, already announced to the
extensions, stored, and referenced by nothing else. It does so only when
releasing every such entry would restore the baseline. Otherwise it
starts nothing, or returns to idle from `CAPTURE_PENDING`, leaves the hint
for a later poll, and, if the current group names a witness, goes on
advertising the checkpoint it already published.

A capture due because the log has no room (decisions/full-log-takes-a-checkpoint)
is no optional maintenance, and a smaller baseline is enough for it: two leases
and `progress_bytes`, which every input leaves free. It is tried again at each
poll while the replica is short.

Why: the code's comments give three reasons. A completed snapshot must
not become a permanent consumer of the resources the next maximal command
needs. A pending capture counts as busy for transitions and replay, so
holding it until capacity returns would block them. Evicting an entry the
protocol is about to reload, or evicting while capture stays deferred
anyway, trades a deferred hint for an endless load and evict cycle.
docs/vsr-api.md "Log and checkpoint transfer" makes deferral part of the
contract. Advertising reserves no payload, and witnesses need it to trim,
so a deferral does not hold it back. Without room no command is admitted to the
log, and those that wait for it keep their payloads, so the baseline might never
return; the one image more is dropped or replaces the old one once published.

Rejected:

- Staying in `CAPTURE_PENDING` until capacity returns: it counted as busy
  and could block view changes and replay indefinitely.
- Evicting any applied entry as progress: at the minimum budgets the entry
  that commit notification or a peer resend had just loaded into a
  one-slot cache was evicted and reloaded forever.
