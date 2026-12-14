# A stream's inactivity timeout reuses handshake_timeout_ns

Kind: question
Affects: `src/io/stream.c`, `include/vsr-io.h`

`stream_touch` arms every stream's inactivity clock with
`options.handshake_timeout_ns`. Each side ends the stream RETRY when it sees
no progress for that long (decisions/stream-inactivity-timeout). A source
throttled by a paused requester makes no send progress, so its timer bounds
it like a dead one. A requester whose caller takes longer than
`handshake_timeout_ns` to complete one window's DATA ops therefore ends
RETRY at the source.

Still to choose: whether to add a dedicated stream timeout option, sized
for slow consumers rather than for a handshake, once real transfers are
measured.
