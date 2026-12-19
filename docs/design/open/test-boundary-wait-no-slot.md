# No test keeps a final old-epoch send waiting for an operation slot

Kind: gap
Affects: `src/epochs.c`, `src/protocol.c`, `tests/regression/dead_backup_apply.c`

After the old primary flushes the new descriptor and committed boundary, it tries
one final announcement in the old epoch to each peer. `send_final_commits`
skips only a peer with a SEND still outstanding at `final_at`; a peer that just
lacks an operation slot still waits (decisions/boundary-final-commit). No test
isolates this distinction. Breaking it costs time, not safety: a skipped peer
would learn the epoch from START_EPOCH or NEW_EPOCH instead.

A test would exhaust the primary's operation slots with other work while this
notice is pending, let `final_at` pass, and check that boundary application
still waits until that peer receives a SEND slot or a later epoch ends the pass.
