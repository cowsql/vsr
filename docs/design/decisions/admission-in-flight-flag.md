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
- Dropping a REQUEST the core refuses at its step gives back only a place
  its own submit took. A queued REQUEST carries a mark when its submit
  inserted its client's entry. Dropping one with the mark passes the mark
  to the next REQUEST of the same client in the events ring. When there is
  none, it ends the admission as a REPLY other than OK does. Dropping one
  without the mark leaves the admission alone: an earlier REQUEST of the
  client, queued or held by the core, may need it.
- A REQUEST that stays queued, because the forwarded ring has no room for
  its RELEASE, keeps its mark until it is dropped. The mark of one the core
  accepts goes with its event: from there, indexing the request or a REPLY
  other than OK ends the admission.
- Admission happens only for a REQUEST the event ring accepts, so one the
  ring refuses never takes a place (decisions/caller-event-rings).

Why: no second structure, and the count is the table's, so the bound the
store enforces when it indexes is the one admission checks. The mark is
enough because REQUESTs enter the core in ring order: the core holds
nothing of the client from before the REQUEST that took the place. The
exception is a request whose admission a REPLY other than OK to another one
ended (open/engine-busy-reply-ends-admission).

Rejected:

- A separate in-flight set. It would have to be kept in step with the
  table, and the two counts could disagree.
- A count of REQUESTs per client instead of the flag and the mark. A retry
  the core merges into a pending request gets no REPLY of its own, so the
  count would leak and keep the place for ever.
