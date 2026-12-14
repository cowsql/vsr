# The log cache evicts only stored entries, one at a time, and relief waits for an idle poll

Governs: `src/protocol.c`, `src/core.c`

A cached log entry is evicted or replaced only once the transaction that
appended or loaded it is stored (`sequence != 0 && sequence <= stored_sequence`).
Three releases do not ask whether an entry is stored: `vsr_protocol_log_clear`
dropping a suffix the transition module discards, the checkpoint module
dropping the prefix below a restored checkpoint, and `vsr_protocol_stop`.
Its
placement `(op - 1) % log_cache_entries` is never taken from an unstored
entry: a proposal, an admitted PREPARE or a log load that needs that slot
waits. Eviction releases one stored entry per call:

- `vsr_protocol_poll` evicts, after all other work, when free leases are
  within two of the reserve or available payload bytes fall below the
  progress reserve;
- `vsr_protocol_relieve_pressure` evicts for an input refused for
  resources, and `src/core.c` calls it only when the poll reports idle.

Why: until its STORE completes, the cache holds the only copy of an entry;
once stored, the indexed store owns it and a bounded log load can bring it
back, even before it is applied. The comments in `vsr_protocol_poll` and
`vsr_protocol_load_log` state both rules. Pressure eviction keeps cache pins
from consuming the reserve that completions and proposals need. Relief
waits for an idle poll because a pin released at admission can be the entry
the next poll consumes. The next poll reloads it before the host retries the
input, and the input evicts it again.
`tests/regression/pressure_reload.c` reproduces that cycle.

Rejected:

- Releasing a pin at admission time, as soon as an input is refused. It
  livelocks a witness whose commit notification reloads the evicted entry.
- Evicting any entry under pressure. An unstored entry would be lost.
