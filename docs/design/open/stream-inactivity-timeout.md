# A stream's inactivity timeout reuses handshake_timeout_ns

Kind: question
Affects: `src/io/stream.c`, `include/vsr-io.h`

`stream_touch` arms every stream's inactivity clock with
`options.handshake_timeout_ns`. Each side ends the stream RETRY when it sees
no progress for that long (decisions/stream-inactivity-timeout). A source
throttled by a paused requester makes no send progress, so its timer bounds
it like a dead one. A requester whose caller holds a full window of DATA
ops takes no frame meanwhile, so once the socket buffers fill neither
side re-arms its clock. A caller
that takes longer than `handshake_timeout_ns` to complete one of them
therefore ends the stream RETRY on both sides.

Still to choose: whether to add a dedicated stream timeout option, sized
for slow consumers rather than for a handshake, once real transfers are
measured.
