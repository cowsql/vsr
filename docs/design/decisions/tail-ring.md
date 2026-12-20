# The tail ring holds write-behind, two records, two headers and a block

Governs: `src/io/store.c`, `src/io/store.h`, `src/io/codec.h`, `tests/unit/store.c`
Formerly: 36, 69

The tail ring is one block-aligned buffer of `cache_bytes`. It mirrors the
file byte for byte over the ranges it holds: an extent maps a ring range
to a file range. It is two things at once:

- write staging: records are packed into it, and writes are issued
  straight from it with fixed buffers;
- the read cache: the last `cache_bytes` of the log stay in it in their
  on-disk form, and hot LOADs are answered by a copy from it
  (decisions/hot-load-copies).

Only bytes not on media are kept from being overwritten. The **written
floor** is the start of the oldest write not complete. The **media floor** is
the written floor in DSYNC mode, and in FDATASYNC mode the end of what a flush
that succeeded covers: a failed flush has the bytes above it written again
from the ring (decisions/failed-flush-writes-again). A STORE whose packing
would overwrite bytes at or above the media floor is held, and so is one that
finds more than `write_behind_bytes` already unwritten. That check comes before the record
is packed, so unwritten bytes exceed `write_behind_bytes` by at most what
one STORE packs: its record and pad and, at a seal, the seal's pad and the
next segment's header. STOREs apply in order, so no STORE after a held one
proceeds until it does.

The hold check simulates the whole packing of the STORE against the
media floor before it touches the ring:

1. the seal's pad, when the record doesn't fit the current segment;
2. the next segment's header, at a block boundary, after a possible ring
   wrap;
3. the record, after a possible ring wrap;
4. its trailing pad.

The STORE is held if the end of that packing would pass the media floor
plus the ring's size. The seal and the wrap happen only once the check
passes.

In FDATASYNC mode the store asks for a flush of its own once the written
bytes no flush covered pass half the ring, and whenever a STORE is held for
the media floor. So the ring stops for a flush only when one takes longer
than packing the other half.

Attach checks the ring rule:

```text
cache_bytes >= write_behind_bytes + 2 * max_record_bytes
               + 2 * header_bytes + block_bytes
```

It guarantees that writes, and the store's own flushes, end every hold. Once
everything is written and flushed the media floor is the written floor, and
the unwritten bytes fit:

- unwritten records take `write_behind_bytes` plus the record that passed
  the check;
- the header and the pads take the rest of the slack.

Why:

- Writes go from the ring with fixed buffers, and the same bytes answer
  hot LOADs, so one buffer is both staging and cache.
- A seal packs a segment header at the next block boundary, possibly after
  a ring wrap, before the record. A slack of two records doesn't cover it.
- A hold that can't end would stall the core, so the rule must make every
  hold end. A write and a flush end whatever the core does, once the disk
  works. A lease does not, so no lease may hold a STORE.
- Without the flush at half the ring, a replica that stores without a SYNC
  would pack to the end of its ring, then wait for a whole flush each time.

Rejected:

- A separate read cache: a second copy of every record, where the ring
  copies only those a LOAD asks for.
- LOAD results that point into the ring, with a `pinned_payload_bytes`
  term in the rule: the term bounds the payload pinned, but neither the
  range a pin covers nor how long it lasts (decisions/hot-load-copies).
- Unbounded holds: the core could stall for ever.
- Holding the seal and the record separately: the seal could pack and the
  record still not fit, and the check would no longer cover the whole
  packing.
- Failing a STORE the ring can't take: the rule makes room by waiting for
  writes, so failing would fence a replica for no reason.
- A larger minimum ring for the unflushed bytes: the rule already ends every
  hold, and the user who wants fewer flushes has `cache_bytes`.
