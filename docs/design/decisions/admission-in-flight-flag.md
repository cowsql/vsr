# Admission counts in-flight incarnations by a flag in the client table

Governs: `src/io/store.c`, `src/io/loop.c`, `tests/unit/engine.c`, `tests/unit/store.c`
Formerly: 44

`max_clients` admission (decisions/max-clients-admission) counts
incarnations in flight by a flag in their client table entry. There is no
other structure: the table's count is the admission count.

- Admitting an incarnation the table doesn't know inserts an entry with
  the flag set. Admission fails when the table, in-flight entries
  included, holds `max_clients` entries.
- Indexing the incarnation's request clears the flag: an APPEND of its
  entry, or the CLIENTS record of its reply. A base file's newer record
  for it clears the flag too, when the file is applied
  (decisions/base-files).
- A TRIM or a TRUNCATE leaves the flag and its entry, and so does a
  RESTORE whose file doesn't cover the incarnation, or that loads none.
- A REPLY whose status is not OK ends the admission whatever the status,
  BUSY included (decisions/routing-details). The engine calls
  `vsr_io_store_replied`, which clears the flag and deletes an entry that
  holds nothing else.
- Dropping a REQUEST the core refuses at its step ends the admission the
  same way. One that stays queued, because the forwarded ring has no room
  for its RELEASE, keeps its admission until it is dropped.
- Admission happens only for a REQUEST the event ring accepts, so one the
  ring refuses never takes a place (decisions/caller-event-rings).

Why: no second structure, and the count is the table's, so the bound the
store enforces when it indexes is the one admission checks.

Rejected: a separate in-flight set. It would have to be kept in step with
the table, and the two counts could disagree.
