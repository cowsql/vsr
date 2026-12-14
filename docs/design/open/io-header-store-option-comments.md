# `vsr-io.h` names store option defaults that nothing applies

Kind: doc
Affects: `include/vsr-io.h`

The comments on `struct vsr_io_store_options` in `include/vsr-io.h` give
defaults: `block_bytes` 4096, `inflight_writes` 2, `segment_bytes`
64 MiB, `sync_delay_ns` 0, `direct_io` 1. Nothing applies them.
`vsr_io_store_check` refuses a zero `block_bytes`, `segment_bytes` or
`inflight_writes` with `EINVAL`, and a zero `direct_io` opens the log
without `O_DIRECT`. `docs/vsr-api.md` says the library has no implicit
capacity or timeout defaults.

The comment on `VSR_IO_WRITE_ERROR_CONTINUE` says "Replicated mode
only". Attach doesn't check it: under `VSR_DURABLE` the store goes
memory-only after a write error all the same, and the next SYNC
completes `FAILED`, which fences the replica.

The corrections:

- Call the values recommended, not defaults, or drop them. Say that
  `direct_io` 0 means a buffered log.
- Say that CONTINUE is meant for replicated mode, and that under
  `VSR_DURABLE` it fences at the next SYNC rather than at the write.
