# A hard state that says what the last one issued said isn't stored

Governs: `src/protocol.c`, `src/protocol.h`

The core keeps a copy of the last hard state it issued, whichever module's STORE
carried it, or of the one it recovered. A pending hard state that says the same
is not stored: the dirty mark clears, and nothing is issued when nothing else is
pending. The same means: view, last normal view, commitment, state, role, the
owed recovery, and the epoch with its boundary, phase and memberships. A record
that goes with a new store's identity is always stored.

A commitment past the written log is clipped to it before the comparison. The
dirty mark then stays, since the rest is owed once the log is written, but the
clipped record isn't stored twice.

Why:

- Every round of a recovery or a catch-up marks the hard state dirty. A member
  whose donor keeps refusing it would store a RECOVERING record for each round,
  and nothing frees them before its next checkpoint, so its log would fill.
- The comparison can't be with the status. A recovery stores its NORMAL record
  while it is still RECOVERING, and it may have to begin again before it acts on
  that record. A core that took RECOVERING for stored would leave NORMAL in the
  store, and a restart would vote without the quorum it needs.
- Nothing waits on the missing record. The state counts as safe once the STORE
  that carried it last is, which is the promise that a new one would have made.
- It is the last one issued, not the last one safe. STOREs take effect in order,
  so what a crash can find later is at least that one.

Rejected:

- Leaving the check to each module that marks the state dirty. There are many,
  and none of them knows what the others issued.
- A wait between two rounds alone. It slows the log's filling and doesn't end
  it.
- Having the store drop the repeated record. It would have to complete a
  transaction that has no record in the log, and every store would need it.
