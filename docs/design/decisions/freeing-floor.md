# A segment slot frees below one floor over every reader, and is reused only once on media

Governs: `src/io/store.c`, `src/io/store.h`, `tests/unit/store.c`
Formerly: 35, 78, 111, 112

A sealed segment slot frees only when every record in it is below the
freeing floor. The floor is the minimum of:

- the record of the oldest retained entry;
- the `appended` of every kept version (a version a TRUNCATE removed,
  kept until RECLAIM passes it);
- the RECLAIM revision;
- the client base plus one, but only while a CLIENTS change is above the
  base (decisions/base-files says what the base is);
- the read floor of any capture still reading result bytes from the log.

The slot must also be fully written, and no queued LOAD of the log may
still read from it, a hot one included: freeing kills the slot's ring
extents, so the ring no longer answers for its file range.

The RECLAIM revision and the client base count as of the sequence on
media: `flushed`, or `written` in DSYNC mode.

- A RECLAIM above that sequence applies as far as it. The rest applies as
  flushes or O_DSYNC writes advance it.
- A base change above it keeps the older base in the floor until then, and
  it is the older base that a CLIENTS change must be above. A change that
  lowers the base lowers the floor at once.
- In memory-only mode (CONTINUE after a write error) nothing is written
  any more, so every term applies at once.

A freed slot is reused only once the superblock naming the new start
segment is on media.

- It is `FREEING` until a superblock write issued after the free
  completes. A slot freed while a write was out waits for the next one.
- In FDATASYNC mode it is then `FLUSHING` until a flush issued after that
  completion completes. The store issues that flush on its own behalf, as
  soon as none is out, without waiting for a SYNC's target. A flush in
  flight at the completion doesn't count.
- An O_DSYNC write is on media at its completion. In memory-only mode the
  slot is free at once, and the write error that enters that mode frees
  the `FREEING` and `FLUSHING` slots.

A STORE that needs a slot frees first, then in memory-only mode takes a
slot of the table beyond the file, then grows the file, then holds:
while a slot is `FREEING` or `FLUSHING`, or while a RECLAIM or base term
waits for the media (asking for a flush when one would advance it). It
fails `FAILED` only when nothing can free. The code fails it sooner, while
a capture or a queued load keeps the slot that would free
(open/store-slot-fail-transient-holds).

The client table is one table holding, per client, the completed record,
the retained entry and the in-flight state. It is recovered from
`clients-<anchor>` plus the CLIENTS records after the client base.

Why:

- One floor rule covers every reader. One client table keeps `max_clients`
  accounting exact.
- The base term exists for the CLIENTS records that no base file holds.
  With none above the base it would keep slots that nobody reads. A new
  store's base is 0 until its first checkpoint, so a member that lost its
  log, and whose donor keeps failing, would fill its new log with the
  records of its recoveries and fail, at this start and at each later one.
- A truncated version's record can be older than the oldest retained
  entry's, and a read in flight or queued must not see a rewritten slot.
- A superblock must name a present start segment, even if a slot was freed
  while a write was out.
- In FDATASYNC mode a completed superblock write may still be in the page
  cache. A crash that loses it, while the reused slot's new header
  persisted, leaves the older superblock naming a start slot that holds
  another segment: `CORRUPT` with nothing acknowledged lost.
- The store's flush can't wait for a SYNC's target: that SYNC may name the
  STORE held for this very slot.
- A crash brings back any revision from the sequence on media on, and the
  recovered row must serve its whole log and every client's record. A
  RECLAIM or PUBLISH above that sequence would otherwise free the records
  of a revision recovery can still return.

Rejected:

- Two client tables.
- Freeing by trim point and reclaim floor only, or by the retained entry
  alone: a truncated version's record or a queued read would lose its
  bytes.
- Reusing a slot at the completion of any superblock write, or converting
  it at the write's completion in FDATASYNC mode: the write may not be on
  media.
- A flush after every superblock write: it costs a flush where nothing
  waits.
- Using the SYNC's own flush: it waits for `flush_target`, which may be the
  held STORE's.
- Requiring the core to RECLAIM at or below its durable sequence.
- A base history.
- The base term at all times (above).
- Comparing the last CLIENTS change with the base in memory: while a base
  change waits for the media, a crash can bring back the older base, whose
  file lacks the record.
- Bounding the terms by the durable floor on media. It closes the residual
  of decisions/durable-floor, but a slot would wait for a later record or an
  idle write to carry the floor, where the sequence on media is enough for a
  crash.
