# No test keeps a boundary waiting for a member that lacks an operation slot

Kind: gap
Affects: `src/protocol.c`, `tests/regression/dead_backup_apply.c`

Before a primary announces the RECONFIGURE that ends its epoch, it waits until
every other member has been sent the commitment. Once `boundary_at` has passed
it leaves out only a member whose SEND is still outstanding. One with no SEND
outstanding only lacks an operation slot and is still waited for
(`boundary_waits`; decisions/boundary-final-commit). No test reaches that case:
with the rule broken by hand, so that such a member is left out too,
`tests/regression/dead_backup_apply` and
`tests/regression/boundary_from_view_change` still passed.

Breaking the rule costs time, not safety: the member would miss the final
commit and learn the epoch from START_EPOCH or NEW_EPOCH.

The memory cluster's 64 operations never run out there. A test would give the
primary few operations and withhold completions so that none is free while the
boundary waits, let time pass `boundary_at`, and check two things: the primary
stays in the old epoch, and once a slot is freed the member is sent the
commitment before the epoch changes. It must hold back the live backups'
START_EPOCH, which would end the wait early.
