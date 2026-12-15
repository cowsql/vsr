# A stream handle recurs after 2^30 - 1 streams on one index

Kind: gap
Affects: `src/io/stream.c`

`stream_take` steps a stream entry's generation at each new stream and
wraps it from `STREAM_GENERATION_MAX` (2^30 - 1) back to 1. A handle,
`generation << 32 | index`, and the SERVE and DATA op ids that carry the
same generation therefore recur once their index has served 2^30 - 1
more streams. A caller that kept a stale handle or op id that long would
have its WRITE, CLOSE or completion taken by an unrelated stream, where
`stream_resolve` should refuse it as `EINVAL`
(decisions/stream-handles-and-op-ids).

The wrap needs about a billion streams on one table entry, so it is far
out of reach for the transfers streams carry today.

To close it: either retire an index whose generation is exhausted, or
state how long a handle stays unique. Today `src/io/stream.h` says a
handle is "never reused", and `include/vsr-io.h` says nothing.
