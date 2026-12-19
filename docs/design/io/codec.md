# Codec

Covers: `src/io/codec.c`, `src/io/codec.h`, `src/io/wire.h`, `src/io/cursor.c`, `src/io/cursor.h`, `src/io/crc32c.c`, `src/io/crc32c.h`
Contract: `include/vsr-io.h`
Tests: `tests/unit/codec.c`, `tests/unit/cursor.c`, `tests/unit/crc32c.c`, `tests/fuzzy/frame.c`, `tests/fuzzy/entry.c`

## Purpose

The codec is the only code in the library that knows byte layouts. It
turns the core's logical host graphs (`include/vsr.h`) into bytes and back,
for the network and for the store. It also holds the two primitives that
every reader of those bytes uses: the cursor and CRC32C.

- `src/io/wire.h` holds every layout as a C struct, with its size pinned by
  a static assertion. The structs document the layout and give the offsets
  and sizes; no code casts received bytes to them.
- `src/io/codec.c` encodes and decodes those layouts. It also computes the
  sizes the rest of the I/O layer is planned from: the largest frame, the
  largest store record, the largest segment header and the decode regions.
- `src/io/cursor.c` is the bounded reader every decoder reads through.
- `src/io/crc32c.c` is the library's one CRC32C.

This doc holds every byte layout on the wire: the preamble, the frame,
HELLO, MESSAGE and its nested objects, and the stream frames.
[io/link.md](link.md) and [io/stream.md](stream.md) describe what links and
streams do with those frames, and link here for the bytes.

`src/io/wire.h` also defines the store's on-disk structures: the
superblock, the segment header, the record with its change descriptors,
the pad, and the clients file. [io/store-format.md](store-format.md)
describes them. This doc says only how the codec encodes and checks them.

The codec is pure. It does no I/O, allocates nothing, reads no clock and
keeps no state between calls. Every function works on memory its caller
supplies.

## Invariants

1. **C1, one place for layouts.** Every structure on the wire or on disk
   is a struct in `src/io/wire.h`, and a `_Static_assert` pins its size.
   Every layout is little-endian with natural alignment, and every
   structure is a multiple of 8 bytes. Every byte run (a blob, a result, a
   stream payload) is followed by zero bytes up to the next multiple of 8,
   so on the wire the next header stays 8-aligned. On disk, two trailing
   4-byte CRCs break that, which C2 allows: a segment header's makes its
   length 4 more than a multiple of 8 (records start at a block boundary
   after it), and the one after each clients file record makes the record 4
   more than a multiple of 8 too, so the records after the first, and the
   trailer, can start 4 bytes off.
2. **C2, fields through helpers, never casts.** Encoders write every field
   with the little-endian helpers of `src/io/codec.h` (`vsr_io_put_u32`,
   `vsr_io_put_u64`). Decoders read every field through the cursor
   (`vsr_io_cursor_u16`, `_u32`, `_u64`, `_i32`). A header may therefore be
   unaligned or split across cursor pieces.
3. **C3, a bounded cursor.** `position <= length` always holds. Every
   cursor accessor either succeeds or fails and leaves the cursor
   unchanged. On success it advances, except `peek` and `crc`, which never
   move.
4. **C4, strict decoding.** A decoder accepts only bytes that an encoder
   could have produced:
   - reserved fields and padding bytes are zero;
   - presence flags carry no unknown bit;
   - types and kinds are known;
   - an entry's body consumes exactly its `body_length`;
   - a MESSAGE, HELLO or stream body leaves no byte over.

   Anything else is `VSR_EINVAL`. The core checks value domains (roles,
   phases, the order of views and ops), not the codec
   ([core/validate.md](../core/validate.md)).
5. **C5, limits on both sides.** Given the core's `struct vsr_limits`, a
   decoder returns `VSR_ELIMIT` for any of these:
   - a membership above `VSR_MAX_MEMBERS`;
   - an entry array above `batch_entries`;
   - a blob above `command_bytes`, `result_bytes` or `manifest_bytes`;
   - blob bytes totalling more than `message_bytes` in one message, or in
     the entries of one `vsr_io_codec_get_entries` call.

   `vsr_io_codec_get_entry_at` counts only the entry it decodes against
   `message_bytes`. The other store payload decoders count no total, and
   `get_identity` and `skip_client_record` take no limits. The encoding
   walks apply the same rules when they are given the limits: the message
   digest, and `vsr_io_codec_record_bytes` with a new total for each
   change. `vsr_io_codec_put_record`, `vsr_io_codec_put_segment` and the
   vectored encoder are given none and check only the graph's shape.
6. **C6, one encoding per graph.** Each object has one encoding walk,
   shared by the measuring, copying and vectored sinks. So the digest, the
   network encoder and the store record produce the same bytes for the
   same object, and an entry encodes identically in a PREPARE and in an
   APPEND record. Decoding an encoding yields a logically equal graph, and
   a decoded MESSAGE re-encodes to the bytes it came from. A store record
   does so only when it is canonical: its payloads follow the descriptors
   in order with no gap, overlap or byte over. The record decoders accept
   others (see "Store structures").
7. **C7, zero-copy decoding.** A decoded blob is one span into the bytes
   the cursor reads (count 0 when it is empty); payload bytes are never
   copied. A blob whose bytes cross a cursor piece boundary is
   `VSR_EINVAL`. The decoded graph is valid exactly as long as those bytes
   stay pinned.
8. **C8, sized regions.** A region of `vsr_io_codec_message_region` bytes
   holds the decoded graph of any MESSAGE within the limits. A region of
   `vsr_io_codec_load_region` bytes holds the graph of any LOAD result. A
   decoder that runs out of region returns `VSR_ELIMIT`, which happens only
   with a region smaller than these.
9. **C9, sized frames and records.** No MESSAGE within the limits encodes
   to a frame larger than `vsr_io_codec_frame_limit`. No transaction
   within the limits that holds each change type at most once, PUBLISH
   and RESTORE counted apart, encodes to a record larger than
   `vsr_io_codec_record_limit`. The core's transactions have that shape:
   `src/owned.c` refuses a repeated type. The digest and
   `vsr_io_codec_record_bytes` refuse anything larger with `VSR_ELIMIT`.
10. **C10, a resumable encoder.** `vsr_io_encoder_emit` can stop after any
    byte and resume there on its next call. All its calls together produce
    exactly the frame header and the body that the digest measured, as
    long as the graph has not changed since its digest. A walk that ends
    at another length is `VSR_EINVAL`. The encoder misses a change that
    keeps the length; only the receiver's body CRC check can catch it.
11. **C11, one checksum.** `vsr_io_crc32c` is CRC32C (Castagnoli) and
    chains: `vsr_io_crc32c(vsr_io_crc32c(0, a, n), b, m)` is the checksum
    of `a` followed by `b`. Its hardware and portable paths return the same
    value for every input.

## How it works

### Conventions

- Integers are little-endian, `u32` and `u64` in the tables below. The one
  signed field, a stream end's `status`, is an `i32` in two's complement.
- Counts are 32-bit. Blob sizes are 64-bit, as in `vsr.h`. Lengths that
  describe wire structures (frames, records, entry bodies) are 32-bit,
  because a frame fits one slab and a record fits one segment.
- A flag bit in the structure before an optional object says whether the
  object is present. No object has a NULL encoding.
- Enumerated fields carry the values of the public enums unchanged:
  - a MESSAGE's `type` is an `enum vsr_message_type`;
  - an entry's `type` is an `enum vsr_request_type`;
  - a member's `role` is an `enum vsr_member_role`;
  - a HELLO's `handshake` is an `enum vsr_io_handshake_mode`;
  - a stream end's `status` is an `enum vsr_io_status` up to CANCELLED.

  Renumbering one of these enums changes the wire.
- `VSR_IO_WIRE_VERSION` (`include/vsr-io.h`, 3) versions the frame and
  handshake format. Every frame header carries it; older versions are rejected
  before decoding any body.

### Preamble

A connection starts with the dialer's 8-byte preamble, `VSR_IO_WIRE_MAGIC`:
"VSRIO" and three zero bytes. `include/vsr-io.h` defines it so that a
caller-owned listener can tell the engine's connections from its own
clients. Frames follow in both directions. The link writes and checks the
preamble ([io/link.md](link.md)); the codec has no function for it.

### Frame

A frame is a 24-byte header (`struct vsr_io_wire_frame`), a body of
`length` bytes, and nothing else.

| Offset | Size | Field | Rule |
| --- | --- | --- | --- |
| 0 | 4 | magic | `VSR_IO_FRAME_MAGIC`, "FRM1" |
| 4 | 2 | version | `VSR_IO_WIRE_VERSION` |
| 6 | 2 | kind | HELLO 1, MESSAGE 2, STREAM_REQUEST 3, STREAM_CHUNK 4, STREAM_END 5 |
| 8 | 4 | length | body bytes, a multiple of 8, at most the receiver's limit |
| 12 | 4 | body_crc | CRC32C of the body; 0 for an empty body |
| 16 | 4 | header_crc | CRC32C of bytes 0 to 15 |
| 20 | 4 | reserved | zero |

`vsr_io_codec_put_frame` writes a header for a body whose length and CRC
the caller computed. `vsr_io_codec_get_frame` checks the header CRC, the
magic, the version, the kind and a zero reserved field. It also checks that
the length is a multiple of 8 and within the limit it is given. It returns
`VSR_EINVAL` when any check fails.

It does not check the body. Once the whole body has arrived, the caller
runs `vsr_io_cursor_crc` over it and compares the result with `body_crc`,
before anything decodes it. A link passes its frame limit less the header,
and its frame limit is the pool's `slab_bytes`, so a frame fits one slab
(decisions/frame-fits-one-slab).

### HELLO

The body of a HELLO frame is exactly 32 bytes (`struct vsr_io_wire_hello`):

| Offset | Size | Field | Rule |
| --- | --- | --- | --- |
| 0 | 4 | handshake | the sender's `enum vsr_io_handshake_mode`, at most KEYED |
| 4 | 4 | purpose | PEER 1 or STREAM 2 |
| 8 | 8 | node | the sender's node identity |
| 16 | 8 | nonce | a value from the engine's generator (decisions/engine-entropy) |
| 24 | 8 | reserved | zero |

HELLO is the frame of the TRUSTED handshake. `vsr_io_codec_get_hello`
checks only the shape above, and a body of any other length is
`VSR_EINVAL`. The link refuses a second HELLO, and one whose mode differs
from its own or whose node is `VSR_IO_NO_NODE`. A dialer also refuses one
whose purpose or node differs from the ones it dialed; an acceptor refuses
one whose node is unknown or is its own ([io/link.md](link.md)). A frame
of another wire version never reaches the HELLO decoder, because the frame
header check refuses it. Nothing compares the nonce: it is reserved for the
keyed handshake (open/link-keyed-handshake).

### MESSAGE

A MESSAGE body is the 56-byte envelope (`struct vsr_io_wire_message`),
then the body that its type selects.

| Offset | Size | Field |
| --- | --- | --- |
| 0 | 8 | cluster hi |
| 8 | 8 | cluster lo |
| 16 | 8 | epoch |
| 24 | 8 | view |
| 32 | 8 | from |
| 40 | 4 | type (`enum vsr_message_type`) |
| 44 | 4 | flags, zero |
| 48 | 8 | number |

| Type | Body after the envelope |
| --- | --- |
| PREPARE | `prepare{u64 committed}` (8), ENTRIES |
| PREPARE_OK, COMMIT, EPOCH_STARTED | none |
| START_VIEW | LOG_STATE |
| DO_VIEW_CHANGE, RECOVERY, RECOVERY_RESPONSE | `recovery{NONCE, u32 flags, u32 reserved}` (32), then LOG_STATE when `flags & VSR_IO_WIRE_RECOVERY_STATE` (1) is set |
| GET_STATE, GET_LOG | `fetch{NONCE, REVISION, u64 first, u64 end, u64 max_bytes, u32 max_entries, u32 reserved}` (80) |
| NEW_STATE, LOG, STATE_UNAVAILABLE | `state_chunk{NONCE, u64 first, u64 next}` (40), LOG_STATE |
| START_EPOCH, NEW_EPOCH | EPOCH |
| CHECKPOINT | CHECKPOINT |
| START_VIEW_CHANGE, READ_PROBE, READ_ACK | NONCE |
| RESTART_CALL | `restart_call{NONCE nonce, u64 ballot, u64 leader, u32 gone, u32 flags}` (48), then EPOCH |
| RESTART_ANSWER | `restart_answer{NONCE nonce, NONCE hold, u64 promised, u32 answer, u32 flags}` (64), then LOG_STATE when `flags & VSR_IO_WIRE_ANSWER_STATE` (1) is set |

Each nested object is a fixed header followed by what it names:

| Object | Bytes | Layout |
| --- | --- | --- |
| NONCE | 24 | `{u64 incarnation hi, u64 incarnation lo, u64 counter}` |
| REVISION | 24 | `{u64 incarnation hi, u64 incarnation lo, u64 sequence}` |
| BLOB | 8 + bytes | `{u64 size}`, then `size` bytes and zero padding to 8 |
| MEMBER | 16 | `{u64 id, u32 role, u32 reserved}` |
| MEMBERSHIP | 16 + members | `{u64 epoch, u32 count, u32 faults}`, then `count` MEMBERs (`count <= VSR_MAX_MEMBERS`) |
| EPOCH | 16 + memberships | `{u64 boundary, u32 phase, u32 flags}`, the current MEMBERSHIP, then the previous one when `flags & VSR_IO_WIRE_EPOCH_PREVIOUS` (1) is set |
| CHECKPOINT | 32 + rest | `{u64 id hi, u64 id lo, u64 op, u64 view}`, its EPOCH, then the manifest BLOB (`<= manifest_bytes`) |
| ENTRY | 56 + body | `{u64 op, u64 epoch, u64 view, u64 client hi, u64 client lo, u64 number, u32 type, u32 body_length}`, then the body by type: COMMAND a BLOB (`<= command_bytes`), RECONFIGURE a MEMBERSHIP, CHECK_EPOCH `{u64 epoch}`, NOOP nothing |
| ENTRIES | 8 + entries | `{u32 count, u32 reserved}`, then `count` ENTRYs (`count <= batch_entries`) |
| LOG_STATE | 88 + rest | `{REVISION, u64 view, u64 last_normal_view, u64 committed, u64 log_begin, u64 log_end, u64 survived, u32 origin, u32 partial, u32 flags, u32 reserved}`, its EPOCH, its ENTRIES, then a CHECKPOINT when `flags & VSR_IO_WIRE_LOG_CHECKPOINT` (1) is set |

Both restart message types require a body. RESTART_CALL's `flags` and
RESTART_ANSWER's `answer` carry the public restart flags. The answer's
wire `flags` are separate: only the state-presence bit is allowed, and
an included LOG_STATE must have an empty ENTRIES array. The codec checks
this structure; the core checks ballots, nonces, public flags and the
other protocol domains. The local RESTART event has no wire encoding.

An entry's `body_length` is the byte count of its encoded body, a multiple
of 8, so a reader can step over an entry without decoding it. The blob
bytes of one message, summed over all its BLOBs, are at most
`message_bytes`.

### Stream frames

| Kind | Body |
| --- | --- |
| STREAM_REQUEST | `{u32 length, u32 reserved}`, then `length` request bytes (`<= VSR_IO_STREAM_REQUEST_BYTES`, 4096) and zero padding to 8 |
| STREAM_CHUNK | `{u64 offset, u32 length, u32 reserved}`, then `length` payload bytes and zero padding to 8 |
| STREAM_END | `{u64 bytes, i32 status, u32 reserved}` (16); `status` is an `enum vsr_io_status` from OK to CANCELLED |

A chunk has no CRC of its own, because the frame's `body_crc` covers its
payload. A source sends at most `stream_chunk_bytes` per chunk, and a
receiver takes any length that its frame limit lets through. The chunk
decoder returns the offset and the payload, as one span into the frame.
What a wrong offset or a wrong END byte count does to the stream is
described in [io/stream.md](stream.md).

A request whose bytes start with `VSR_IO_LIBRARY_MAGIC` ("VSRLIB" and two
zero bytes) is the engine's own. It is exactly 56 bytes
(`struct vsr_io_wire_library_request`):

| Offset | Size | Field | Rule |
| --- | --- | --- | --- |
| 0 | 8 | magic | `VSR_IO_LIBRARY_MAGIC` |
| 8 | 4 | version | `VSR_IO_LIBRARY_REQUEST_VERSION`, 1 |
| 12 | 4 | kind | CLIENTS 1: the clients file of a replica's snapshot |
| 16 | 16 | cluster | hi, then lo |
| 32 | 8 | replica | the source replica whose directory holds the file |
| 40 | 16 | snapshot | id hi, then lo |

`vsr_io_codec_get_library_request` refuses any other size, magic, version
or kind.

### Store structures

The store's layouts are in `src/io/wire.h` next to the frames, and
[io/store-format.md](store-format.md) describes them. The codec does this
much with them:

- A record is a 48-byte header, one 24-byte descriptor per change, and the
  change payloads, padded to 8. `vsr_io_codec_put_record` copies every
  payload span with the same walks as the network encoder. An APPEND's
  entries are therefore the ENTRY bytes of a PREPARE (C6), and a CLIENTS
  payload is client records with their result bytes. It derives each
  descriptor's offset and length, and stamps the generation, run and
  flushed sequence that the store passes. It checks the transaction's
  shape (1 to `VSR_MAX_STORE_CHANGES` changes, each with the count and
  data its type needs, including a count-zero, payload-free RESTORE),
  not the limits. It returns `VSR_ELIMIT` when the
  record does not fit the buffer or 32 bits.
- `vsr_io_codec_get_record` reads a header and reports a record, a PAD, or
  the end (zero fill, a foreign magic, or too few bytes for a header). For
  a record it checks the header CRC, a count of 1 to
  `VSR_MAX_STORE_CHANGES`, and a length that is a multiple of 8 and holds
  the descriptors. A length above the limit it is given is `VSR_ELIMIT`,
  with the header, which its CRC vouches for. For a PAD it checks
  only a length of at least 8 that is a multiple of 8, since no CRC covers
  a PAD. `vsr_io_codec_check_record` checks the payload CRC over the rest
  of the record.
- `vsr_io_codec_get_change` checks one descriptor's shape: a known type
  with the count and presence of data that the type needs, zero `first`
  for RESTORE, an offset past
  the record header, and an offset and length that are multiples of 8 and
  sum within 32 bits. It does not check that the payload lies after the
  descriptors and inside the record; the store and the snapshot reader
  check that.
- The payload decoders `get_entries`, `get_entry_at`, `get_client_record`,
  `get_hard_state` and `get_checkpoint` apply C4, C5 and C7 to the bytes of
  one change. `get_entry_at` steps over the entries before the one it
  decodes by their `body_length`, which must be a multiple of 8, without
  decoding them. `get_identity` checks the zero reserved field.
  `skip_client_record` reads a client record's fixed part and steps over
  its padded result. It checks neither the padding nor `result_bytes`,
  because its callers check the bytes' CRC first.
- `vsr_io_codec_put_superblock` writes one block, whose bytes past the
  structure are zero. `_get_superblock` refuses fewer bytes than the
  structure, and checks the magic and the CRC, which every format has in the
  same place. It returns any format for the store to judge. In this one it
  also checks the zero reserved field and the zeros up to the end of the
  block that the structure names, as far as the bytes go.
- `vsr_io_codec_put_segment` writes the fixed part, the state and a CRC
  over all the bytes before it, then zeroes the rest of the header area. It
  derives the flags: STATE when an identity is given, ANCHOR when a
  checkpoint is too. It returns `VSR_EINVAL` when the identity and the hard
  state are not given together, or for a checkpoint without them. It
  returns `VSR_ELIMIT` when the header does not fit `header_bytes` or 32
  bits. `_get_segment` checks the magic and the format, known flags, ANCHOR
  only with STATE, a zero reserved field, a length that holds the fixed
  part and the CRC and fits the area, the CRC, and a zero rest of the area.
  It then decodes the state that the flags announce, which must consume
  the bytes before the CRC exactly. When a limit alone stops it, it returns
  `VSR_ELIMIT` with the fixed part.
- The clients file has a 64-byte header, then records each followed by its
  own CRC32C, then a 16-byte trailer. The trailer's CRC chains over the
  header and over every record without its own CRC. The codec writes and
  checks each part, and the caller carries the running CRC from part to
  part. `get_clients_header` checks the magic, the format and the header's
  CRC. `get_clients_record` checks the record's CRC, then decodes it as
  `get_client_record` does. `get_clients_trailer` checks the magic, the
  chained CRC and the zero reserved field. It returns the count, which
  the caller compares with the count it expects.

### The cursor

A cursor (`struct vsr_io_cursor`) reads one logical byte sequence made of 1
to `VSR_IO_CURSOR_PIECES` (4) contiguous pieces.
`vsr_io_cursor_init` borrows an array of pieces.
`vsr_io_cursor_init_one` keeps its single piece inside the cursor, so a
copy of such a cursor stays valid on its own. Empty pieces are allowed, and
the cursor skips them.

- `read`, `skip` and `align` advance; `peek` copies without advancing.
  `align` skips to the next multiple of a power of two without inspecting
  the bytes it skips. The codec's decoders read padding instead, to check
  that it is zero.
- `span` claims the next bytes and returns their address. When they lie in
  one piece it sets `contiguous`, and a decoder keeps the pointer as a
  span. When they cross a piece boundary, it returns the first byte's
  address with `contiguous` false and still advances. The caller then
  either rejects the input or copies the bytes through a copy of the cursor
  taken before the call. A span of 0 bytes is a non-NULL address that is
  never dereferenced.
- `crc` chains CRC32C over the next bytes, piece by piece, without moving.
  A frame's or a record's CRC is checked this way over the bytes that are
  then decoded.
- `u16`, `u32`, `u64` and `i32` read little-endian integers byte by byte,
  so they work at any alignment and across a piece boundary. `i32` copies
  the bits, which avoids an implementation-defined conversion.

Every accessor first checks the bytes remaining, and fails without moving
when there are too few (C3). Inside, the cursor keeps the index of the
piece that holds the next byte and the offset within it. It steps over
empty and consumed pieces at once.

The library builds only one-piece cursors. A frame that straddles two
receive slabs is copied into a fresh slab first (decisions/held-runs), and
a store record never crosses a segment or a tail-ring wrap
(decisions/frame-fits-one-slab, open/codec-multi-slab-frames). The tests
drive multi-piece cursors through the frame, MESSAGE, stream, clients file
and entry decoders.

### CRC32C

`vsr_io_crc32c` computes CRC32C with the reflected polynomial `0x82F63B78`
and an initial value and final XOR of `0xFFFFFFFF`, as iSCSI, ext4 and SCTP
do. Its `crc` argument is the value returned for the preceding bytes, or 0
to start (C11). The checksum of zero bytes is therefore 0.

On x86-64 under GCC or Clang, it uses the SSE4.2 `crc32` instruction when
the CPU reports SSE4.2 at run time, eight bytes per step through unaligned
loads. Otherwise it uses a byte-at-a-time table
(`vsr_io_crc32c_portable`). `src/io/crc32c.h` exposes the table path so
that tests can compare the two. The function is pure and thread-safe.

The I/O layer and the client bookkeeping share this one implementation,
and it is not public (decisions/helpers-deferred).

### Encoding

Every encoder is a walk over a host graph that hands byte runs to a sink.
The runs are header bytes built on the stack through the little-endian
helpers, payload spans where they live, and zero padding. The walk checks
the graph's shape as it goes:

- a blob's spans sum to its size, and none is empty;
- counts agree with their arrays;
- reserved fields are zero;
- an entry's body matches its type.

Given limits, it also checks them (C5). Three sinks share every walk:

- **measure** counts the bytes and, for the digest, checksums them;
- **copy** writes into a bounded buffer, for store records and segment
  headers;
- **vector** builds the vectors of a network send.

Sending a MESSAGE takes two steps:

1. `vsr_io_codec_message_digest` walks the message once, with the
   measuring sink and the replica's limits. It returns the body length
   (envelope included) and the body's CRC32C. This is the only time the
   codec reads payload bytes for the network. It returns `VSR_ELIMIT` for a
   body that would make the frame larger than `vsr_io_codec_frame_limit`,
   and `VSR_EINVAL` for a malformed graph.
2. `vsr_io_encoder_begin` binds the message with its length and CRC. Each
   `vsr_io_encoder_emit` then produces the next vectors of the frame,
   header first:
   - header runs, and payload spans shorter than `VSR_IO_INLINE_BYTES`
     (256), are copied into a writer over the free run of the link's send
     ring;
   - longer payload spans are referenced where they are, so a send never
     copies a body;
   - a vector that ends where the next run starts is extended instead of
     adding a new one.

`emit` stops when it runs out of vectors, writer room or its byte `budget`,
or when the frame is complete (`done`). The encoder remembers only the byte
offset it reached. The next call walks the message again from the start
and skips that many bytes (C10). A message may therefore span several
sends, and the SEND pins the referenced bytes until its completion
([io/link.md](link.md)).

The store's encoding (`vsr_io_codec_put_record`, `vsr_io_codec_put_segment`)
is a plain copy into the buffer the store gives. The store sizes a record
beforehand with `vsr_io_codec_record_bytes`; `put_segment` measures the
header itself.

### Decoding

`vsr_io_codec_decode_message` decodes one MESSAGE body. It takes a cursor
over exactly that body, the replica's limits and a region, and builds the
host graph in the region: the `vsr_message`, its body struct, an epoch
with its memberships and member arrays, a checkpoint, an entry array with
one `vsr_blob` and one `vsr_span` per COMMAND, and so on. The region is a
bump allocator (`struct vsr_io_bump`) over caller memory. An allocation
that does not fit returns NULL, and the decoder then returns `VSR_ELIMIT`.

The decoder reads every field through the cursor and rejects what C4
forbids. It counts blob bytes against the per-object limits, and against
`message_bytes` for the whole message (C5). Each blob becomes one span into
the cursor's bytes (C7). Once the body is decoded, a byte left in the
cursor is `VSR_EINVAL`. On failure the cursor and the region are left
partly used, and the caller discards both.

### Sizes

The sizing functions compute, with checked arithmetic, the bounds the
engine plans its memory from. Each returns `VSR_EINVAL` for a NULL
argument, and `VSR_ELIMIT` when the arithmetic overflows or the result
does not fit its type: 32 bits for the frame and record limits, `size_t`
for the others. Each is a runtime term of the limits (`batch_entries`,
`message_bytes`, `result_bytes`, `manifest_bytes`) plus constants that do
not depend on them: the wire constants of `src/io/wire.h`
(`VSR_IO_WIRE_ENTRY_MAX`, `VSR_IO_WIRE_EPOCH_MAX` and the others, each the
size of the largest encoding at `VSR_MAX_MEMBERS`) for the wire limits, and
`sizeof` of the fixed records of `src/shapes.h` for the regions
(decisions/fixed-descriptor-records).

- `vsr_io_codec_frame_limit`: the largest MESSAGE frame, header included.
  It bounds a PREPARE of `batch_entries` entries and the largest body
  with a log state: a state chunk with `batch_entries` entries or a
  RESTART_ANSWER with a larger fixed header but no entries. Both log
  states can hold an epoch and a checkpoint with its own epoch and
  manifest. Each entry counts at
  `VSR_IO_WIRE_ENTRY_MAX`, its largest body: a blob header with its
  padding, a membership of `VSR_MAX_MEMBERS`, or a check-epoch body. The
  blob bytes count once, as `message_bytes`. A
  replica attaches only when this limit is at most `slab_bytes`
  (decisions/frame-fits-one-slab).
- `vsr_io_codec_message_region`: one alignment of slack, the
  `vsr_message`, and the largest of the PREPARE, state chunk and restart
  answer graphs. Each entry costs `sizeof(struct vsr_shape_entry)`, the
  largest of its three bodies (a blob with `VSR_MAX_SPANS` spans, a
  membership with `VSR_MAX_MEMBERS` members, a check-epoch). The chunk and
  answer allow a `vsr_shape_epoch` and a `vsr_shape_checkpoint`; only the
  chunk allows entries. The decoder uses one span
  per blob, so the region holds more than the decoded graph needs.
- `vsr_io_codec_load_region`: one alignment of slack, a `vsr_loaded`, and
  the largest of three results:
  - a recovered row: a `vsr_recovered`, a `vsr_shape_epoch` for its hard
    state and a `vsr_shape_checkpoint` for its anchor, with the manifest
    bytes, all copied (decisions/recovered-row-deep-copy);
  - `batch_entries` entries, each a `vsr_shape_entry`;
  - one client record, a `vsr_shape_client`.
- `vsr_io_codec_record_limit`: the largest record of a transaction of the
  shape C9 names, built from the parts that `src/io/codec.h` lists: one
  change of each type with a payload, PUBLISH and RESTORE both, and eight
  descriptors (decisions/max-record-bytes). Their fixed part is
  `VSR_IO_WIRE_RECORD_FIXED`.
- `vsr_io_codec_segment_limit`: the meaningful bytes of the largest segment
  header, `VSR_IO_WIRE_SEGMENT_FIXED` and the manifest bytes.

## Edges

- **Links** ([io/link.md](link.md)). The link reads frame headers with
  `vsr_io_codec_get_frame`, checks the body CRC with `vsr_io_cursor_crc`,
  and decodes HELLO. It writes the preamble, HELLO and frame headers. It
  digests each MESSAGE it is asked to send, and drives the encoder into
  its send ring and vectors (decisions/send-build-ring).
- **Streams** ([io/stream.md](stream.md)). The stream module encodes and
  decodes the three stream frames, and decodes the library request.
- **Engine and replicas** ([io/engine.md](engine.md)). The engine decodes a
  MESSAGE body into a lease region, then checks its cluster
  (decisions/message-and-load-leases). Attaching a replica computes the
  frame limit, which must fit a slab, and the message and load regions.
- **Store** ([io/store.md](store.md),
  [io/store-format.md](store-format.md)). The store does these:
  - sizes records and copies them into its tail ring
    (decisions/tail-ring);
  - scans records with `get_record`, `check_record` and `get_change`;
  - decodes LOAD results and recovered state with the payload decoders;
  - writes and reads superblocks and segment headers, and reads clients
    file records.
- **Snapshots** ([io/snapshot.md](snapshot.md)). The snapshot module
  encodes the library request, names clients files, writes and checks
  their header and trailer, and scans store records for client rows.
- **Client** ([client.md](../client.md)). The client bookkeeping uses
  `vsr_io_crc32c` for the checksum of its state image, and nothing else
  here.
- **The core** ([core/validate.md](../core/validate.md)). The core checks
  the decoded graph's values when it takes the event. The codec checks
  shape and limits only, so the core may still refuse a graph that the
  codec accepts.

## Failure handling

The codec reports and never acts: it closes nothing and frees nothing.

- `VSR_EINVAL` means malformed bytes on decode, or a malformed graph on
  encode.
- `VSR_ELIMIT` means one of these: a count or size beyond the limits, a
  region or output buffer too small, or a size computation that overflows.
- `VSR_OK` with `done` false from `emit` means the frame is not finished.
- `vsr_io_codec_get_record` returns `VSR_OK` with the kind END for zero
  fill, a foreign magic or too few bytes. It returns `VSR_EINVAL` for a
  record header that fails its checks, and `VSR_ELIMIT` for one that fails
  only the limit. `vsr_io_codec_check_record` returns
  false on a payload CRC mismatch. The store decides what each means
  ([io/store-format.md](store-format.md)).

The callers decide what a failure costs:

- A link closes the connection on a bad frame header, a body CRC mismatch
  or a bad HELLO.
- The engine drops a MESSAGE body that fails to decode, or that names
  another cluster, and counts it in `frames_rejected`.
- An `emit` that fails closes the link, since the frame it began cannot be
  finished. Debug builds trap there instead, because the core broke its
  pin rule.
- A malformed stream frame ends the stream or closes its link
  ([io/stream.md](stream.md)).
- A refused digest makes the SEND complete with `VSR_IO_RETRY`.

## Tests

- `tests/unit/cursor.c` cuts a 1 to 64-byte sequence at every split into
  one, two and three pieces, and into four pieces with empty ones. It
  checks reads, peeks, skips, spans and their contiguity, alignment, and
  CRCs equal to the one-shot CRC. It checks that a refused access moves
  nothing (C3).
- `tests/unit/crc32c.c` checks published vectors (the CRC catalogue's
  "123456789" and the 32-byte vectors of RFC 3720) and chaining at every
  split. It compares the dispatched and portable paths on random input, at
  every alignment and from any chained start (C11).
- `tests/unit/codec.c` does these:
  - round-trips every message type, every store change, the superblock,
    segment headers and clients file records, at minimal, maximal and
    random shapes, under several limit sets (C6);
  - pins the layout with hand-written encodings, including RESTART_CALL,
    RESTART_ANSWER with and without LOG_STATE, and HARD_STATE (C1); checks
    malformed answer bodies and rejects older frame versions even with a
    valid header CRC (C4);
  - checks the digest against the encoded body, and reproduces the
    reference bytes with bounded encoders, down to one vector, a 24-byte
    writer and a 1-byte budget (C10);
  - decodes through cursors split at random positions, where a cut inside
    a blob must be `VSR_EINVAL` (C7);
  - rejects truncations of each message body (every cut of a body of up
    to 512 bytes, a random sample of longer ones), and checks that 16
    random bit flips in each frame are caught by a CRC. It flips every bit
    of a frame header, of a superblock, and of a clients file's header,
    first record and trailer, and 64 random bits of each segment header
    (C4);
  - checks the sizing functions against the largest legal graphs, decoding
    into regions of exactly the computed size (C8, C9).
- `tests/fuzzy/frame.c` (libFuzzer) feeds arbitrary bytes to six targets:
  a frame (HELLO, MESSAGE or stream body), a store record with its change
  payloads, a superblock, a segment header, a clients file, and a bare
  MESSAGE body. Frames, MESSAGE and stream bodies and clients files are
  split into 1 to 4 pieces; HELLO bodies and the others are read in one.
  It also runs frames, records, superblocks, segment headers and clients
  files with their CRCs recomputed, so that it reaches the fields behind
  them. Nothing may crash, and an accepted input must re-encode within the
  promised sizes, to the same bytes where its encoding is canonical (C4,
  C6, C8, C9). The library request decoder is not fuzzed.
- `tests/fuzzy/entry.c` (libFuzzer) runs `vsr_io_codec_get_entry_at` over
  split APPEND payloads. The call must fail exactly when an independent
  walk over the skipped entries' `body_length` fields leaves the payload.
  An entry it accepts must be within the limits and its region budget,
  re-encode to the bytes it was read from, and agree with
  `vsr_io_codec_get_entries`.

## Known limits

- A frame must fit one slab, and a blob that crosses a cursor piece is
  refused, so a replica's limits cap its largest message
  (open/codec-multi-slab-frames).
- The HELLO nonce is carried but never checked. There is no keyed
  handshake and no per-frame MAC, so a TRUSTED link's integrity is CRC32C
  alone (open/link-keyed-handshake).
- A stream request of up to 4096 bytes may not fit a small slab's frame
  (open/stream-request-frame-limit).
- The encoder walks the message again from its start on every `emit`
  (open/codec-encoder-rewalk).
- Three codec functions have no caller in the library, only in tests
  (open/codec-test-only-functions).
