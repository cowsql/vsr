# A segment slot frees below one floor over every reader, and is reused only once on media

Governs: `src/io/store.c`, `src/io/store.h`, `tests/unit/store.c`
Formerly: 35, 78, 111, 112

A sealed segment slot frees only when every record in it is below the
freeing floor. The floor is the minimum of:

- the oldest record of any retained entry: an APPEND of held entries
  stores lower ops after higher ones (decisions/uncommitted-tail-moves);
- the `appended` of every kept version (a version a TRUNCATE removed or
  such an APPEND replaced, kept until RECLAIM passes it);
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

A freed slot is reused only once the superblock naming the new start
segment is on media.

- It is `FREEING` until a superblock write issued after the free
  completes. A slot freed while a write was out waits for the next one.
- In FDATASYNC mode it is then `FLUSHING` until a flush issued after that
  completion completes. The store issues that flush on its own behalf, as
  soon as none is out, without waiting for a SYNC's target. A flush in
  flight at the completion doesn't count. When the flush fails the slot is
  `FREEING` again: the superblock may be lost, and one is written again.
- An O_DSYNC write is on media at its completion.

**Slots free without a STORE.** Every poll of a `READY` store frees what it can,
so a slot that a load, a capture or a write kept is free once that has ended.
While the log has no room for an entry (decisions/log-room), the poll also asks
for the flush that a RECLAIM or a base term waits for.

A STORE that needs a slot frees first, then grows the file, then holds while
anything under way can free a slot without a later STORE:

- a growth, one that waits for the disk included;
- a slot that is `FREEING` or `FLUSHING`;
- a RECLAIM or base term that waits for the media (the store asks for a flush
  when one would advance it);
- a capture, a queued load or unwritten bytes that keep a sealed slot below
  the floor's other terms.

It fails `FAILED` only when there is none of them: no STORE after it can
run, so nothing would ever free a slot. What the store keeps back, and its growth
ahead of need, keep normal work from getting there (decisions/log-room).

The client table is one table holding, per client, the completed record
and the retained entry. It is recovered from
`clients-<anchor>` plus the CLIENTS records after the client base.

Why:

- One floor rule covers every reader. One client table keeps `max_clients`
  accounting exact.
- The base term exists for the CLIENTS records that no base file holds.
  With none above the base it would keep slots that nobody reads. A new
  store's base is 0 until its first checkpoint, so a member that lost its
  log would keep every record of its recovery, hard states of passing views
  among them, for as long as its donor fails.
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
- A capture and a load end whatever the core does. Failing a STORE while one
  of them keeps the slot would fence a replica that has room a moment later.
- A STORE that waited with nothing under way would hang the replica for ever,
  with no reason in its status. It fails, and `failure` says why.
- A replica without room for an entry sends no STORE until it hears of some, and
  its RECLAIM may come while a load or a capture still reads the slot, or before
  the flush. If only a RECLAIM or a STORE freed slots, it would wait for ever
  with a log that nothing needs.
- With some room the next flush comes anyway, with a SYNC or the write-behind.
  One more for each RECLAIM would cost all traffic.
- A crash brings back any revision from the sequence on media on, and the
  recovered row must serve its whole log and every client's record. A
  RECLAIM or PUBLISH above that sequence would otherwise free the records
  of a revision recovery can still return.

Rejected:

- Two client tables.
- Freeing only at a RECLAIM and for a STORE (above).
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
