# Log loads are bounded by the stored revision's retained begin, offers by the safe one's

Governs: `src/protocol.c`, `src/protocol.h`

The protocol module keeps two log-begin frontiers. `log_begin` is the first
entry the safe revision retains, and log offers describe it. `readable_begin`
is the first entry the stored revision (`stored_sequence`) retains. Each
transaction records the retained begin its TRIM or RESTORE change implies,
and `readable_begin` follows it when the STORE completes, before the
transaction is durable. `readable_begin >= log_begin` always.

Every log load names `stored_sequence`, so `vsr_protocol_load_log` refuses a
range starting below `readable_begin`, and commit notification skips entries
below it. The primary prepares a peer only from `[readable_begin,
stable_end)`. A peer acknowledged below `readable_begin` gets a COMMIT
instead, whose number lies beyond its history, so it discovers an offer and
catches up through state transfer.

Why: a TRIM or RESTORE is readable at `stored_sequence` as soon as its STORE
completes, so a load naming that revision cannot address the compacted
prefix. The store answers such a load NOT_FOUND, and docs/vsr-api.md
"Indexed storage" treats an issued load losing its data as fatal. Offers must
still describe the safe revision, which is what survives a restart. A peer
that the primary cannot prepare still needs a message, or it never learns
that it has to fetch state. `tests/regression/trim_resend.c` reproduces both
outcomes.

Rejected:

- One frontier that moves when the trim is safe. A retry between the trim's
  STORE and its SYNC loaded the trimmed range and latched
  `VSR_FAILURE_STORAGE`.
- Refusing to serve a peer below the retained log. The peer received nothing
  and never started state transfer.
