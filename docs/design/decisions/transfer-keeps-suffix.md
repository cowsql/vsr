# A state transfer keeps the local suffix until a comparison proves it divergent

Governs: `src/transition.c`

The drain phase of a state transfer truncates no stored entry. It only
drops proposals not yet issued to the store. A divergent uncommitted tail
is removed in two places:

- `append_chunk` replaces the suffix from the first entry that differs from
  the selected history, in one TRUNCATE+APPEND+HARD_STATE transaction;
- `fetch_phase` truncates whatever extends past the selected log end once
  the fetch cursor reaches it, with the hard state in the same transaction.

A RESTORE issued by the snapshot phase comes before both, so the suffix it
keeps is checked by the same comparison.

With no room for the first entry that replaces one, `append_chunk` stores the
TRUNCATE and the hard state alone. A full log whose open entries are at their
bound would otherwise hold the stale entry for good: the host counts it until it
is gone, and reports no room while it counts it. What is dropped is proven
different, so no quorum committed it, and the log left is the one that a longer
replacement leaves after its first chunk. So an interruption there is safe for
the same reason.

Why: a transfer can be interrupted by another view. Had it truncated a
matching, quorum-endorsed prefix before fetching, the replica would then
advertise an incomplete log under its previous last normal view, and a
later selection could rank that shorter history as if it were complete.
Keeping the suffix until it is proven different means an interrupted
transfer leaves only histories the replica could already vouch for (the
comment on `drain_phase`; `tests/integration/transitions.c`,
`interrupted_transfer_preserves_suffix`).

Rejected: truncating the uncommitted suffix at drain and refetching it
whole. It is simpler, but it lost endorsed entries whenever a view change
interrupted the transfer, and it refetched entries the replica already
held.
