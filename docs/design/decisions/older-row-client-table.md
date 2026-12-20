# An older row's client table is rebuilt by the core, not checked by the store

Governs: `src/io/store.c`
Formerly: 126

Media corruption above the floor on media can bring back an older row
than the last one written: the residual of decisions/durable-floor,
through slots freed under decisions/freeing-floor. The client table of
such a row is not checked further. The row is consistent when every op of
its log was replayed (decisions/durable-floor) and the core's validation
passes (`log_bounds`: the log reaches the anchor's op). The core then
rebuilds every client's completed record above the anchor by replaying
that suffix and storing its results again before it serves.

Why: a CLIENTS record the older row lacks completed a request above the
anchor, since the anchor's file holds everything at or below it, and
that request's entry is in the log the row holds, so replay regenerates
the record. Only acknowledged transactions above the floor on media are
lost, which is the residual of decisions/durable-floor and is not widened
by freeing.

Rejected:

- Bounding freeing by the durable floor on media: a slot would wait for a
  later record or an idle write to carry the floor, where the sequence on
  media is enough for a crash (decisions/freeing-floor).
- A recovery check of the client base against the start segment: the
  header's base predates the segment's records, so it says nothing about
  records freed under a later base.
