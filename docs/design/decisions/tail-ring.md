# The tail ring holds write-behind, pins, two records, two headers and a block

Governs: `src/io/store.c`, `src/io/store.h`, `src/io/codec.h`, `tests/unit/store.c`
Formerly: 36, 69

The tail ring is one block-aligned buffer of `cache_bytes`. It mirrors the
file byte for byte over the ranges it holds: an extent maps a ring range
to a file range. It is three things at once:

- write staging: records are packed into it, and writes are issued
  straight from it with fixed buffers;
- the read cache: the last `cache_bytes` of the log stay in it in their
  on-disk form, and hot LOAD results point into it;
- a pinned floor: a LOAD lease pins its ring range, and unwritten bytes
  are pinned until their write completes.

A STORE whose packing would overwrite pinned bytes is held, and so is one
that finds more than `write_behind_bytes` already unwritten. That check
comes before the record is packed, so unwritten bytes exceed
`write_behind_bytes` by at most what one STORE packs: its record and pad
and, at a seal, the seal's pad and the next segment's header. STOREs
apply in order, so no STORE after a held one proceeds until it does.

The hold check simulates the whole packing of the STORE against the
pinned floor before it touches the ring:

1. the seal's pad, when the record doesn't fit the current segment;
2. the next segment's header, at a block boundary, after a possible ring
   wrap;
3. the record, after a possible ring wrap;
4. its trailing pad.

The STORE is held if the end of that packing would pass the pinned floor
plus the ring's size. The seal and the wrap happen only once the check
passes.

Attach checks the ring rule:

```text
cache_bytes >= write_behind_bytes + pinned_payload_bytes
               + 2 * max_record_bytes + 2 * header_bytes + block_bytes
```

It guarantees every hold ends:

- unwritten records by `write_behind_bytes` plus the record that passed
  the check;
- pinned LOAD bytes by `pinned_payload_bytes` plus two record alignments;
- the header and the pads by the rest of the slack.

Why:

- Writes go from the ring with fixed buffers, and hot loads point into it,
  so one buffer serves both with no second copy.
- A seal packs a segment header at the next block boundary, possibly after
  a ring wrap, before the record. A slack of two records doesn't cover it.
- A hold that can't end would stall the core, so the rule must make every
  hold end.

Rejected:

- A separate read cache: a second copy of bytes the ring already holds.
- Unbounded holds: the core could stall for ever.
- Holding the seal and the record separately: the seal could pack and the
  record still not fit, and the check would no longer cover the whole
  packing.
- Failing a STORE the ring can't take: the rule makes room by waiting for
  pins and writes, so failing would fence a replica for no reason.
