# A known client's admitted request can lose its place in the client table

Kind: question
Affects: `src/io/store.c`, `src/io/loop.c`

Found by reading the code; no test keeps it.

`vsr_io_store_admit` returns true for an incarnation the table already
knows, and sets no in-flight flag on its entry. Only the entry's completed
record or retained op then keeps the place. If a change removes those while
the new request is still queued, or held by the core and not stored, the
entry is deleted:

- a TRUNCATE of the client's only retained op, when it has no completed
  record;
- a RESTORE whose file doesn't cover the client, when the log keeps no op
  of it.

Admission then no longer counts the client, though
decisions/max-clients-admission says an incarnation is in flight from its
admission until it is indexed or replied to. Another client can take the
place, and the APPEND of the first one's request then finds the table full
and completes `FAILED`, which fences the replica.

Still open: whether the core can keep or accept a request across such a
TRUNCATE or RESTORE and then append it. A replica that is not the primary
answers the request instead, which ends the admission.

To close it: show that the core can't, or set the flag for a known
incarnation too. The second needs a rule for a retry that the core merges
into a pending request, since it gets no REPLY of its own.
