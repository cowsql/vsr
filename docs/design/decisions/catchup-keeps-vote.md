# A catch-up persists a view-change fence, not a recovery

Governs: `src/transition.c`

A backup that cannot follow a PREPARE or COMMIT in place (a later view, a
gap in its log, or a state that is not NORMAL) starts a catch-up discovery
(`begin_discovery`, not warming). It enters VIEW_CHANGE and marks its hard
state dirty, so a VIEW_CHANGE record is persisted. It does not enter
RECOVERING and does not incur a quorum-recovery debt. After the transfer it
persists NORMAL in the new view and acknowledges the primary.

Why: missing messages do not invalidate an intact voting history. The
replica's own log and hard state are still authoritative through its
committed prefix; only its tail is behind. Persisting a view-change fence
keeps that eligibility across a later restart in durable mode, which then
restores VIEW_CHANGE rather than demanding a quorum recovery (a restart
under replicated durability recovers whatever its record says). Only loss
of state
requires a quorum of other NORMAL replicas (the comment on
`begin_discovery`; docs/protocol.md "Restart and persistence"; the test
`intact_gap_keeps_vote` in `tests/integration/transitions.c`).

Rejected: treating a gap as state loss and running quorum recovery. It
would take a replica with an intact history out of every quorum until
`q` other members answered, and with `f = 0` it could never finish.
