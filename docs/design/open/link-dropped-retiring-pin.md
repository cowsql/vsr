# Dropping a node completes SENDs a zero-copy send may still read

Kind: question
Affects: `src/io/link.c`

`vsr_io_node_clear` and the engine's shutdown call `node_queue_drop` with
`all` set. Every queued SEND completes at once (RETRY or CANCELLED),
including the retiring ones still on a closing link's wire. vsr.h lets the
core reuse a message's buffers once its SEND completes. A zero-copy send
of the closing link can still read those bytes until its NOTIF.

The send queue's rules (decisions/send-queue-rules) accept this because the
socket is going away: the peer's CRC32C rejects a frame whose bytes changed.
Every other path waits for the NOTIF (`node_queue_ready`), and the DIAL
deadline drops only the unstarted messages.

Still to choose: whether to keep this narrow breach of the pin rule, or
have node_clear and shutdown hold the retiring messages until their links'
NOTIFs arrive.
