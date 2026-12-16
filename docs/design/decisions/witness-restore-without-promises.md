# A witness RESTORE waits for no retention promises

Governs: `src/checkpoint.c`, `src/transition.c`

When a witness adopts a donor's checkpoint as its remote anchor, the
RESTORE that replaces its prefix is stored at once. It does not wait for
`f + 1` full members to advertise coverage of the anchor. Retention
promises still gate every TRIM a witness stores and the publication of
an advertised remote anchor, and a remote anchor never counts as a fresh
promise.

Why: by the time of the RESTORE the local copy decides nothing.

- In a transfer, a witness that kept its state restores the anchor only when
  the entry it closes with is absent or divergent locally; one that holds that
  very entry keeps its prefix instead. So it belonged to none of the quorums
  that committed the anchored prefix. Every member of those quorums retains or
  covers the prefix, and at least one survives the configured failures.
- In a recovery, the witness may have belonged to all of them. There the
  transition module has already waited until `f + 1` full members hold the
  prefix (decisions/witness-recovers-after-full-members).

The comment in `store_poll` in `src/checkpoint.c` states this.

Rejected: waiting, as TRIM does, for `f + 1` advertisements before the
RESTORE. It deadlocks against a recovering full member that needs the
witness normal before it can advertise again, and a witness recovering at
an old view waited forever once the group changed view. The wait in a recovery
has neither fault: it counts answers of the recovery round, which a full
member gives as soon as it is NORMAL, and a higher view restarts that round.
Seeded simulator
runs found both; `tests/regression/recovery_coverage.c` and
`tests/regression/witness_prefix.c` reproduce them.
