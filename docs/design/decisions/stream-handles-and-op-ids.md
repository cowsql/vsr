# A stream handle carries its index's generation, and a stream op id names its kind and chunk

Governs: `src/io/stream.c`, `src/io/stream.h`, `include/vsr-io.h`, `src/io/loop.c`, `tests/unit/stream.c`
Formerly: 93, 100

- A source stream's handle is `generation << 32 | index`. The generation
  has 30 bits and steps at each new stream on the index, from 2^30 - 1
  back to 1, so a handle recurs only after its index has served
  2^30 - 1 more streams (open/stream-generation-wrap).
- SERVE and DATA op ids carry their kind in the top two bits
  (`VSR_IO_STREAM_OP_SERVE`, `VSR_IO_STREAM_OP_DATA`), the generation, a
  unit field and the stream. HANDSHAKE ids have those two bits clear. The
  engine routes a rail COMPLETE by its op id alone.
- A DATA op id's unit field is the low 16 bits of the chunk's sequence in
  its stream (`unit->sequence`, taken from `stream->chunks`), not its
  window slot. A SERVE op id's unit field is zero.
  `vsr_io_streams_data_done` finds the unit by the sequence's distance from
  the head unit's: units are allocated in sequence, and the head moves over
  freed units only.
- A stale or repeated completion is `EINVAL`. The id of a completed DATA op
  does not return with the chunk that reuses its slot, so a repeated one
  stays `EINVAL` until 65536 chunks later.
- At open, a caller cookie that a live caller requester stream uses is
  `EINVAL`, and so is a caller request that begins with
  `VSR_IO_LIBRARY_MAGIC`.
- A handle stays valid for STREAM_CLOSE after the engine ended its stream,
  until the stream's END op is emitted (decisions/stream-early-ends).

Why: The COMPLETE event carries only an id. A table lookup per completion,
or a kind field in the event, would add state or API for nothing.
STREAM_DATA and STREAM_END name the cookie, so two live streams with one
cookie could not be told apart. With the window slot in a DATA id, a window
of w repeats its ids every w chunks: a completion repeated after the ring
wrapped freed the live unit of a later chunk, a second slab release under
the caller's feet, instead of being refused.

Rejected:

- A kind field in the COMPLETE event: API for nothing.
- A per-kind op table: state for nothing.
- The window slot in the DATA id: a repeated completion frees a later
  chunk's unit (above).
- A per-unit generation: the id has no spare bits.
- Scanning the window for the sequence: O(window) per completion.
