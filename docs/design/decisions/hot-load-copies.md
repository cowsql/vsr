# A LOAD answered from the tail ring is copied into a slab

Governs: `src/io/store.c`, `src/io/store.h`, `src/io/engine.c`, `src/io/loop.c`, `tests/unit/store.c`

A hot LOAD, one whose records are all in the tail ring, is answered from a
copy:

- The store takes a FREE pool slab, copies each record the result needs
  into it once, and decodes the entries with spans into the slab. The lease
  takes the slab, as it does a cold read's. Nothing points into the ring,
  so a lease never holds a STORE.
- A LOG batch is cut before the record that would not fit the slab, never
  before the first: the largest record fits a slab
  (decisions/max-record-bytes).
- Without a free lease or a FREE slab the LOAD stays in its queue, and
  every poll tries it again. Its records may leave the ring meanwhile; it is
  then read cold, in the cold order (decisions/hot-loads-pass-cold-reads).
- An empty result takes a lease and no slab.
- The payload CRC of a hot record is not checked: the store wrote these
  bytes itself.

Why:

- The core's log cache keeps a LOG result's lease until later entries
  overwrite the ones it holds. If the result pointed into the ring, the
  STORE that has to pack over it would be held, and so would every STORE
  after it. The entries that would end the hold need those STOREs, so the
  hold would never end.
- A bound on pinned payload does not help. A pin reaches from the result's
  first record to its last, with unrelated records between them, and
  `head` moves away from it for as long as the lease lives.
- Every lease has a slab in the pool (decisions/lease-slabs), so the copy
  finds one without taking another user's.

The cost is one copy, of at most a slab, for each hot LOAD. In return the
ring rule needs no room for pinned bytes (decisions/tail-ring), and a LOAD
lease has one shape.

Rejected:

- A hot window, which reads cold any record further than a set distance
  behind `head`: it bounds the distance when the pin is made, not while it
  lasts.
- A bound on a pin's span: the hold ends with the lease, whatever the span.
- Pointing into the ring and copying only once a STORE is held: the core
  already holds the spans, and they cannot move.
- Reading a hot record from the file: a disk read for bytes in memory, and
  a record whose write is not complete cannot be read.
