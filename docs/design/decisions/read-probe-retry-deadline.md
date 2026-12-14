# Failed read probes wait for the round's retry deadline

Governs: `src/reads.c`

A read round repairs every missing acknowledgment one way: when its
`retry_at` passes, it probes again each member of the current membership
that has not acknowledged, with the same nonce and floor, and re-arms the
deadline one `retry_ns` later. Before the first `TIME` event a round has no
`retry_at` and nothing is sent again; the first poll with time set treats
the retry as due. A `SEND` of a probe or an acknowledgment that completes
with a failure changes nothing in the module. A lost probe, a lost
acknowledgment and a failed send are therefore handled alike.

Why: the comment in `vsr_reads_complete` says so: an immediate retry at
completion could spin forever when an adapter rejects every submission.
Waiting for the deadline bounds the probe rate by `retry_ns` whatever the
adapter does. `include/vsr.h` only asks that SEND failures retry protocol
work, which the deadline does.

Rejected: resending the probe from the failed completion. With an adapter
that fails every SEND, each completion would emit another SEND at once,
with no time passing between them.
