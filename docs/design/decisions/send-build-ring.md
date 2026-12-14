# A link's send slab is a ring, and one build per link collects what it sends

Governs: `src/io/link.c`, `src/io/link.h`, `src/io/stream.c`
Formerly: io-design 82

- A link's send slab is a ring addressed by unwrapped 64-bit counters, with
  a contiguous writer area that skips to the slab's start when the space
  left at its end is too small.
- A link has one BUILD: vectors, plus the bytes below `stream_offset`.
  Control bytes, encoded messages and stream frames append to it. It is
  emitted when nothing is in flight on the link and an entry is free
  (decisions/send-flag-rule).
- A short result leaves the unsent tail of the vectors as the next build,
  so stream offsets never rewind.
- A vector contiguous in memory with the previous one merges into it.
- The floor and `notified_offset` are the minimum over the link's live
  sends.

Why: rewinding the encoder after a short send would move the end of every
queued message (decisions/send-queue-rules). The NOTIFs of one socket may
complete in any order, so a per-send offset cannot advance the notified
mark. One build serves the core's frames and the streams' frames alike.

Rejected: two vector arrays per link, to build while a send is in flight;
re-encoding the remainder after a short send, which moves message ends;
per-send notified offsets, which NOTIFs completing out of order break.
