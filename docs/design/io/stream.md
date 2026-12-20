# Streams

Covers: `src/io/stream.c`, `src/io/stream.h`
Contract: `include/vsr-io.h`; `docs/vsr-api.md` "Log and checkpoint transfer"
Tests: `tests/unit/stream.c`, `tests/integration/streams.c`

## Purpose

A stream is a bulk byte flow from a source node to a requester, over a
link of its own: a STREAM-purpose link with the same handshake as a peer
link. A large transfer, such as the files behind a SNAPSHOT_FETCH, then
never delays the protocol messages on the peer links.

The stream module holds both sides of every stream. The requester dials,
sends a request and receives chunks. The source accepts, serves the
request and sends chunks from caller buffers or from file ranges. Both
sides are driven by ops and events on the engine's rails
(`include/vsr-io.h`, "Bulk streams"):

```text
 requester                                          source
 app ── STREAM_OPEN {cookie, node, request} ─▶ engine
        engine dials, handshakes, sends request ─────▶ engine
                                                      └─▶ STREAM_SERVE {stream, node, request} ─▶ app
                                            engine ◀── COMPLETE(SERVE, OK) ── app
                                            engine ◀── STREAM_WRITE {stream, buffers | file} ── app
        engine ◀── chunks, CRC32C each ◀────────────── engine: buffers in place,
 app ◀── STREAM_DATA {cookie, offset, bytes}            file ranges read into slabs
 app ── COMPLETE(DATA) releases the slab ─▶ engine  app ◀── STREAM_WRITTEN {stream, write}
        ...                                         engine ◀── STREAM_CLOSE {stream, status} ── app
 app ◀── STREAM_END {cookie, bytes, status}         app ◀── STREAM_END {stream, bytes, status}
```

The request bytes are the caller's, at most `VSR_IO_STREAM_REQUEST_BYTES`
(4096). That is where differential transfer lives: the requester sends
what it has, and the source decides what to ship.

The engine uses streams too. A request that begins with
`VSR_IO_LIBRARY_MAGIC` is the snapshot module's (the clients half of a
snapshot fetch). The source engine serves it itself and never offers it to
the caller.

## Invariants

1. **One live stream per handle.** A source stream's handle is
   `generation << 32 | index`. The generation has 30 bits, is nonzero,
   and steps at each new stream on that index. A handle or op id resolves
   only while its stream is live and its generation is current
   (decisions/stream-handles-and-op-ids).
2. **Op ids name their kind.** SERVE and DATA op ids carry
   `VSR_IO_STREAM_OP_SERVE` or `VSR_IO_STREAM_OP_DATA` in their top two
   bits, then the generation, a 16-bit unit field and the 16-bit stream
   index. HANDSHAKE ids have the top two bits clear, so the engine routes a
   rail COMPLETE by its id alone. A DATA id's unit field is the low 16 bits
   of the chunk's sequence in its stream, never its window slot.
3. **The window bounds both sides.** A stream holds at most
   `stream_window` units: DATA ops outstanding at the requester, and chunk
   reads or chunk sends in flight at the source. A source also queues at
   most `stream_window` writes (decisions/stream-write-queue).
4. **Bytes arrive once and in order.** The requester takes a chunk only at
   its current offset, and forwards its DATA ops in stream order. A chunk
   at any other offset is a protocol error.
5. **Pinned until the kernel is done.** A source unit handed to the link
   (SENT), with its slab or the caller's buffers, is freed only once the
   link's `notified_offset` passes its frame, or once the link entry is
   gone (an entry is freed only after its records complete, NOTIFs
   included). A plain send releases at its result; a zero-copy send
   accepted by the executor releases at its NOTIF. An early end frees
   the units the link never took at once, and a read in flight at its
   completion. The requester's request bytes stay pinned the same
   way until its END op. The source's copy stays in its receive slab until
   the SERVE completes.
6. **WRITTEN before END.** Every queued write of a caller stream gets one
   STREAM_WRITTEN, in write order, once it is fully chunked and its last
   unit is freed. This holds when the stream ends early too. The END op
   follows the last WRITTEN (decisions/stream-op-leases). A library
   stream's writes leave the queue in the same order with no op.
7. **One END op.** A caller's requester stream gets exactly one
   STREAM_END, once every DATA op is completed and its link's sends are
   notified. Its cookie is reusable from then on. A source stream gets one
   only if the caller accepted its SERVE. A library stream hears its end
   through `vsr_io_snapshots_stream_end` instead.
8. **A decided status holds.** A stream that is not yet ending takes the
   status of the first end that reaches it. A stream already ending keeps
   its status, with two exceptions (decisions/stream-early-ends). A source
   whose END frame has not reached the kernel (`sent_offset`) takes the
   status of a later loss. A source's read failure, which comes before its
   END frame is queued, sets `FAILED` over the status of the caller's
   CLOSE.
9. **The requester closes first.** The requester closes its link at the
   END frame. The source keeps its link after its END op until the
   requester's close reaches it, or until its inactivity timer fires
   (decisions/stream-close-order).
10. **No close from a send completion.** `vsr_io_streams_sent` never
    closes a link. The module sets `link_gone` before every close it
    issues, so the synchronous `link_lost` that the close triggers changes
    nothing.
11. **The engine's files stay the engine's.** A caller stream's FILE write
    never names one of the engine's file slots
    (decisions/caller-file-slots).
12. **Library requests stay the library's.** A caller's STREAM_OPEN never
    sends a request that begins with `VSR_IO_LIBRARY_MAGIC`. A source never
    offers such a request to its caller as STREAM_SERVE.
13. **Cookies are unique.** No two live requester streams of the caller
    share a cookie.

## How it works

### Tables

`vsr_io_streams_size` lays out one region: `limits.streams` stream
entries, then `stream_window` units per stream, then `stream_window`
queued writes per stream. Each stream's units and writes are rings. The
size is `ELIMIT` for more than 65535 streams, for a window over 65535
(the 16-bit fields of an op id), and on overflow. The engine binds one
deadline of kind `VSR_IO_DEADLINE_STREAM` to each entry after init.

A unit is one chunk:

- At the requester, a unit is a DATA op at the caller or the library. It
  holds one reference on the slab its bytes lie in.
- At the source, a unit is a chunk frame from its creation until the
  link's `notified_offset` passes it. It goes READING (a FILE chunk being
  read into its slab), READY, then SENT.

Units are allocated in ring order. A unit freed out of order frees its
slot only once the older ones are free, because the ring's head moves over
freed units only.

A stream's state is DIALING or REQUESTED at the requester and SERVING or
OPEN at the source. Both sides go ENDING once an end is sent, received or
decided. ENDING drains the units, the writes, an outstanding SERVE and the
link's sends before the END op.

### Three routines

- `stream_drive` makes every step that needs no link close. At the
  requester, that is the request frame. At the source, it frees notified
  units, chunks, sends, queues the END frame and emits WRITTEN ops. The
  entry points that can unblock such a step call it: write, close, a SERVE
  completion, `link_up`, `sent`, a read completion, a library request's
  serve, and poll.
- `stream_finish`, called from poll only, emits the END op once nothing of
  the stream is outstanding, and frees the stream once its link is gone
  too. A requester's link is gone by then. A source lingers on its link
  after the END op (invariant 9). While a stream waits for nothing but that
  poll, `vsr_io_streams_poll_due` makes prepare's deadline now
  ([the engine](engine.md) "vsr_io_prepare"): a close made after the last
  poll leaves a dialing stream no slot and no deadline.
- `stream_lose` ends a stream early from this side: it closes the link,
  then applies the effects of a loss. It serves a timeout, a protocol
  error, a refused request frame and the shutdown. A loss the link module
  reports goes through `link_lost`, which applies the same effects.

A loss decides the status (invariant 8), disarms the inactivity timer,
drops a pending request frame, and at the source stops chunking (see
"Failure handling"). A source's read failure keeps its link for the END
frame instead.

The link module calls back synchronously: `link_lost` from
`vsr_io_links_close`, and `sent` from a send completion. So the module
closes a link only at `link_up` (a refused request frame), at an inbound
frame, at a deadline and at the shutdown, never inside `sent`
(invariant 10). The link refuses a frame too large before it reports
`EBUSY`, so a request frame retried from `sent` is never refused.

### Requester

STREAM_OPEN calls `vsr_io_streams_open` with owner CALLER. It is `EINVAL`
for:

- a request over `VSR_IO_STREAM_REQUEST_BYTES`, or with bytes and a NULL
  pointer;
- a caller request with the library prefix;
- a cookie that a live caller requester stream uses, found by a scan of
  the table (open/stream-open-cookie-scan);
- a closing engine.

It is `ELIMIT` with no free stream. Otherwise it dials through
`vsr_io_links_open_stream`. The dial is `EINVAL` for an unknown,
caller-dialed or own node and for a link module shutting down, and
`ELIMIT` with a full link table (decisions/stream-links). The stream
starts DIALING with status `RETRY`.

At `vsr_io_streams_link_up` the stream becomes REQUESTED and queues the
request frame. `EBUSY` from `vsr_io_links_send_frame` leaves the frame
pending, and the next `sent` or poll retries it. Any other refusal is
permanent: the stream ends `FAILED` and the link closes `-EMSGSIZE`
(open/stream-request-frame-limit).

Each chunk frame at the current offset becomes a unit and a STREAM_DATA op
naming the cookie, the offset and the bytes. The unit retains the slab the
bytes lie in (`vsr_io_pool_retain`). That slab is part of the registered
pool, so the caller can write the bytes to its own file with a
fixed-buffer write and no copy. A zero-length chunk is consumed without an
op.

`vsr_io_streams_frame` returns false when `stream_window` units are
outstanding, or when a caller stream finds no room in the forwarded ring.
The link then keeps the frame and retries it at every poll. Meanwhile it
pauses its receive, so the TCP window throttles the source
(decisions/paused-stream-receive). A full forwarded ring also makes that
poll report MORE.

The caller's completion (`vsr_io_streams_data_done`) finds the unit by the
distance of the id's sequence from the head unit's. It frees the unit and
its slab reference. It is `EINVAL` for any id that is not outstanding, and
a completed id recurs only 65536 chunks later.

The END frame sets the status: the frame's status when its byte count
equals the bytes delivered, `FAILED` otherwise. The requester then closes
its link and disarms its inactivity timer, so waiting for the caller's
DATA completions is untimed. Once every unit is freed and the link's
sends are notified, the next poll emits STREAM_END with the bytes
delivered and the status, and frees the stream. STREAM_END ends the lease
on the STREAM_OPEN's request bytes. The engine emits no RELEASE op for it
(decisions/stream-op-leases).

### Source

An accepted STREAM link waits for its request frame. These close the link
`-EPROTO` and count in `frames_rejected`: a first frame of another kind,
a malformed request, and a library request that does not decode. In a
closing engine the link closes `-ECANCELED`. With no free stream, or no
room in the forwarded ring for a caller request, the frame stays in the
link and is retried at poll. These checks follow the decoding, so a
malformed request is refused at once. The link is not yet bound to a
stream, so its idle close still applies.

The stream is then created SERVING with status `RETRY`. Its link is bound
to it (`links.links[link].stream`), which exempts the link from the idle
close (decisions/stream-links).

- A library request goes to `vsr_io_snapshots_serve`
  (decisions/snapshot-stream-hooks). `OK` opens the stream with owner
  LIBRARY. The snapshot module then feeds one FILE write and a CLOSE
  through `vsr_io_streams_write` and `vsr_io_streams_close`, naming the
  stream by `vsr_io_streams_handle`. Any other status ends the stream with
  an END frame of that status.
- A caller request becomes a STREAM_SERVE op naming the handle, the node
  and the request bytes. The bytes stay pinned in their receive slab until
  the SERVE completes (`vsr_io_streams_served`). `OK` opens the stream.
  Any other status refuses it: the END frame says `RETRY`, and no END op
  follows. A SERVE completed `OK` after the stream was lost still marks it
  accepted, so its END op follows.

STREAM_WRITE (`vsr_io_streams_write`) queues a write on an OPEN source
stream. It is `EINVAL` for a handle that names no OPEN source stream, for
an unknown write kind, for malformed buffers (a NULL span array with
spans, a NULL span with bytes, spans that do not add up to the blob's
size), and for a caller stream's FILE range on an engine file slot. It is
`AGAIN` with `stream_window` writes queued. The engine keeps the caller's
span array, not a copy, until the write's WRITTEN.

Chunking turns the queued writes, in order, into units while the window
has room:

- A BUFFERS write is sliced into chunks of at most `stream_chunk_bytes`
  and `VSR_IO_STREAM_CHUNK_VECTORS` (64) spans, READY at once. The chunk's
  vectors reference the caller's buffers in place. The link decides
  whether the kernel sends them zero-copy ([the links](link.md)).
- A FILE write is cut into reads of `stream_chunk_bytes`, each into a pool
  slab taken as an internal user, from the engine's reserve
  (decisions/no-splice). With no slab free, chunking stops until the
  next drive. Prepare issues each read as
  `READ | FIXED_FILE | FIXED_BUFFER` from the write's slot into the slab,
  under slot kind STREAM. With no SQE room or no free slot, the read waits
  for the next prepare. A short read
  resumes the chunk. A result of 0, an error, or more bytes than asked
  ends the stream `FAILED` (see "Failure handling").
- A zero-length write takes no unit and gets its WRITTEN in its turn.

Units are sent in stream order, so a unit still reading blocks the later
ones. Each is one chunk frame through `vsr_io_links_send_frame`, with the
CRC32C the module computes over the body header and the payload. The
frame's bytes are the codec's ([the codec](codec.md)), and the
receiving link checks the CRC. `EBUSY` stops the pass until the next
`sent` or poll. Any other refusal stops it too: the link is no longer
established, and its loss follows. A SENT unit is freed once the link's
`notified_offset` passes its frame, which releases its slab for a FILE
chunk.

STREAM_CLOSE (`vsr_io_streams_close`) sets the END due with the caller's
status. The END frame goes out after the last chunk of the last write and
carries the bytes chunked. The END op follows the last WRITTEN, once that
frame is notified or the link is gone. The stream then lingers on its link
until the requester's close reaches it as a loss, or until the inactivity
timer closes it. The next poll frees it (decisions/stream-close-order,
open/stream-source-linger).

A library source gets no WRITTEN, since its writes are the snapshot
module's.

### The inactivity timer

Each stream's deadline is `handshake_timeout_ns` after its last progress.
A `handshake_timeout_ns` of zero leaves it unarmed. Progress is the dial's
`link_up`, a frame received, a frame queued, send progress (each `sent`),
a read completion before the source aborts, or a caller call: open, write,
close of an OPEN stream, a SERVE completion while SERVING, or a DATA
completion while REQUESTED. A popped deadline ends the stream `RETRY` and
closes its link `-ETIMEDOUT`. The requester's timer covers the dial. The
source's covers the SERVE at the caller, the drain after CLOSE and the
linger. A requester disarms its timer at the END frame, and a stream whose
link is gone has none (decisions/stream-inactivity-timeout).

A DATA completion re-arms the requester's timer while it is REQUESTED.
The poll after the completion pops deadlines before the link retries the
frame the window held. A requester whose caller is slow but moving
therefore does not time out between its completion and that retry.

## Edges

- **Links** ([io/link.md](link.md)). The link module dials
  (`vsr_io_links_open_stream`), reports `vsr_io_streams_link_up` and
  `link_lost`, and hands each stream frame to `vsr_io_streams_frame` with
  its slab. An established link calls `vsr_io_streams_sent` at send release
  and at a zero-copy result that does not close the link. The stream module
  sends through `vsr_io_links_send_frame` and closes through
  `vsr_io_links_close`. A
  stream link's frames share the link's one build
  (decisions/send-build-ring). A frame the stream module cannot take
  pauses the link's receive (decisions/paused-stream-receive).
- **Codec** ([io/codec.md](codec.md)). It puts and decodes the
  STREAM_REQUEST, STREAM_CHUNK and STREAM_END bodies and the library
  request. Its END decoder refuses a status outside `OK` to `CANCELLED`,
  which is why STREAM_CLOSE refuses one too.
- **Snapshots** ([io/snapshot.md](snapshot.md)). Three direct calls
  carry library streams (decisions/snapshot-stream-hooks):
  `vsr_io_snapshots_serve` at the request frame,
  `vsr_io_snapshots_stream_data` for each requester chunk (completed with
  `vsr_io_streams_data_done`), and `vsr_io_snapshots_stream_end` for the
  end of either side. The snapshot module opens its requester streams
  with owner LIBRARY.
- **Engine** ([io/engine.md](engine.md)).
  - `vsr_io_submit` maps STREAM_OPEN, STREAM_WRITE and STREAM_CLOSE to the
    module's calls. It routes a rail COMPLETE to `vsr_io_streams_served`
    or `vsr_io_streams_data_done` by its kind bits, and reports a refused
    completion as `EINVAL`.
  - Its poll dispatches STREAM deadlines, then polls the links, then the
    streams. Its prepare and complete carry the FILE reads.
  - SERVE, DATA, WRITTEN and END ops go out through its forwarded ring.
  - The pool's reserve counts one window of chunk reads per stream.
  - `vsr_io_close` shuts the links down, then the streams, and is done
    once `streams.active` is zero.
- **The caller fulfilling FETCH.** A requester whose stream ends `RETRY`
  fails its FETCH with `RETRY`, and the core rediscovers a source. The
  caller completes the core op only after STREAM_END (`include/vsr-io.h`).

## Failure handling

| Cause | The side that sees it | The peer |
| --- | --- | --- |
| Link loss, reset or EOF | `RETRY` | `RETRY` |
| Inactivity timeout | `RETRY`, link closed `-ETIMEDOUT` | `RETRY` |
| Link shutdown or stream shutdown of the engine | `CANCELLED` | `RETRY` |
| A frame the stream's state refuses | `FAILED`, link closed `-EPROTO` | `RETRY` |
| END whose byte count differs (requester) | `FAILED` | its own status |
| Request frame the link refuses (requester) | `FAILED`, link closed `-EMSGSIZE` | no stream |
| SERVE refused (source) | no END op | END(`RETRY`) |
| Library serve refused (source) | no end hook | END(the snapshot module's status) |
| FILE read error, or the file ends inside the range (source) | `FAILED` | END(`FAILED`) |

Every row follows invariant 8: a stream already ending keeps its status,
so a source whose END frame reached the kernel before a loss keeps it. A
read failure after the caller's CLOSE still ends the stream `FAILED`.
Refused frames are a chunk or an END at the source, a second request, a
request at the requester, a chunk at the wrong offset and a malformed
body. They count in `frames_rejected` (decisions/stream-early-ends). A
frame of another kind (a HELLO or a MESSAGE) on an established stream link
is the link module's to refuse: it closes the link `-EPROTO` and counts
it, and the stream ends as for a link loss. A frame on a link bound to no
live stream of its own also counts, and closes the link `-EPROTO`.

At the source, an early end stops chunking (`aborted`):

- Units not yet handed to the link are freed. A read in flight is freed
  at its completion.
- `offset` falls back to the first byte the link never took. For a failed
  read that is the failed chunk's first byte, so the END frame of a read
  failure counts only the bytes sent.
- The queued writes are marked chunked, so each still gets its WRITTEN.
- SENT units wait for `notified_offset` to pass their frame or for the
  teardown of the link entry.

What the caller may still call:

- STREAM_CLOSE is `OK` once per accepted source stream. That is while the
  stream is OPEN, and after the engine ended it under the caller until its
  END op is emitted, when the close changes nothing. It is `EINVAL` after
  the caller's own close or refusal, once the END op went out, and for a
  status outside `OK` to `CANCELLED`.
- STREAM_WRITE is `EINVAL` once the stream is not OPEN.
- After a loss the stream is freed right after its END op. A CLOSE or
  WRITE racing the unread op finds no stream and is `EINVAL`
  (open/stream-end-race-einval).
- The caller still completes every SERVE and DATA op it holds. A stream
  is freed, and `vsr_io_close` done, only once they are in.

## Tests

`tests/unit/stream.c` runs the real stream and link modules over two
engines with fake executors and modelled sockets. It adds caller files
behind registered slots (short, random and failing reads) and test
doubles of the snapshot hooks.

- `test_errors` and `test_basic`: refusals and limits; the request,
  chunks, WRITTEN, END and cookie reuse (invariants 6, 7, 13).
- `test_window` and `test_backpressure`: the window on both sides, and a
  requester dripping completions through a small socket buffer while the
  source waits (invariants 3, 4).
- `test_file`: FILE transfers of 0, 1, exact-window and many chunks, with
  short and random reads, EOF and read errors, mixed with BUFFERS writes.
- `test_loss`, `test_protocol`, `test_timeout` and `test_shutdown`: early
  ends on either side at every stage (invariants 8, 9).
- `test_library`: library streams served and requested.
- `test_review_*`: the shutdown order, re-arming at DATA completions and
  at chunks, CLOSE after an engine-decided end, a read in flight at an
  abort, a full forwarded ring, stale and repeated ids (invariants 1, 2),
  a closing engine and an unanswered dial, and an engine file slot
  (invariant 11).
- `test_random`: a seeded walk (`tests/unit/stream SEED`) of transfers
  with random writes, span and receive slicing, held DATA ops and NOTIFs,
  clock jumps and resets. It checks that every byte arrives once and in
  order, every write gets its WRITTEN, every slab reference, slot and link
  is released, no link closes `-ENOBUFS`, and a transfer ends `RETRY` only
  after a refusal, a reset or a clock jump.

`tests/integration/streams.c` runs caller streams between engines over
the simulation: BUFFERS and FILE transfers of edge lengths, backpressure
and bursts, early ends, an idle source, losses and engine closes, and
split and corrupt segments (a corrupt frame ends the transfer `RETRY`,
never with a wrong byte). It also runs streams beside a replica group,
which must commit without a view change. Library streams run in
`tests/integration/snapshots.c`.

## Known limits

- open/stream-inactivity-timeout: the timeout reuses
  `handshake_timeout_ns`, so a caller slower than that per window ends the
  stream.
- open/stream-source-linger: a source's linger can end before a slow
  requester reads the END.
- open/stream-end-race-einval: a CLOSE or WRITE racing an unread
  STREAM_END is `EINVAL`.
- open/stream-request-frame-limit: a request too large for one slab fails
  only at `link_up`.
- open/stream-handle-loose-bits: a handle's bits outside its index and
  generation are not checked.
- open/stream-generation-wrap: a handle recurs after 2^30 - 1 streams on
  one index.
- open/stream-open-cookie-scan: STREAM_OPEN scans the table for its
  cookie.
- open/stream-caller-reaches-library-stream: a caller's STREAM_WRITE,
  STREAM_CLOSE or DATA completion can name a library stream.
- open/link-paused-stream-runs: a paused stream link can still overflow
  its runs, and it keeps its slabs.
- open/engine-pool-reserve-held-slabs: DATA ops the caller holds count
  against the engine's reserve.
- open/snapshot-fetch-no-early-abort: a requester cannot abort a library
  stream.
