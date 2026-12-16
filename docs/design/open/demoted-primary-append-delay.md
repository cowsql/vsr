# A demoted primary can keep a batching delay for its first APPEND as a backup

Kind: bug
Affects: `src/transition.c`, `src/protocol.c`

A backup's APPEND is meant not to wait for a batch, since only a primary's
proposal arms `append_at`. One path leaves the timer armed on a replica that
is no longer primary. This is from reading the code; no test reproduces it.

Leaving NORMAL marks the hard state dirty, so `store_poll` next issues a
STORE that takes up to `batch_entries` waiting entries with it, whatever
`append_at` says, and clears the timer if none is left. One can be left when
more than a batch waits: client requests stop at `batch_entries`, but the
NOOP of a new primary's first read round does not, and a full batch waits
only while no operation is free. The entry beyond the batch then waits for
`append_at`. If the transfer drains first, `drain_phase` discards the entry
by moving `log_end` back to `written_end` and leaves `append_at` set.

If the replica becomes a NORMAL backup before that time, and no later
HARD_STATE issued by `store_poll` has cleared it, the APPEND of a PREPARE
shorter than a batch that brings no new commitment waits for it. The wait
ends at most `batch_delay_ns` after the primary armed the timer. Safety is
not affected, and the reported deadline is right, since `store_poll` does
act at that time.

Clearing `append_at` where `drain_phase` discards the entries would close it,
with a test that leaves one entry beyond a full batch at the demotion.
