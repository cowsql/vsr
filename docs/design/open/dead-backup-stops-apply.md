# A dead backup stops the primary applying

Kind: bug
Affects: `src/protocol.c`
Test: `tests/regression/dead_backup_apply`

A primary stops applying, and so replying, while one backup of three is
unreachable and its SENDs complete RETRY. The I/O layer answers a SEND to a
node it has no link to with RETRY, so a dead backup shows exactly this way.

The primary applies an entry only after it has announced it, and it
announces none while any other member's `commit_sent` (the commitment the
last PREPARE or COMMIT to it carried) is below `stable_commit`:
`vsr_protocol_poll` in `src/protocol.c` issues the final old-group commit
before it notifies a commit. A peer behind by more
than `batch_entries` only gets PREPAREs of its next batch, whose
`committed` is capped at the batch's end. A failed SEND, and the
retransmission timer every `retry_ns`, rewinds the peer's `sent` to what it
acknowledged, so the next PREPARE carries the same batch again and the
peer's `commit_sent` never reaches the commitment. Request
`batch_entries + 1` commits and is never applied.

The memory cluster completes every SEND OK at once, which hides it. The
test crashes one member of three before the first request, completes each
SEND to it RETRY when time advances, and expects each of 24 requests to be
replied.

It is closed when a primary goes on applying and replying with one backup
unreachable; the test then passes and leaves `XFAIL_TESTS`.
