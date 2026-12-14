# A hot LOG batch pins the ring from its lowest record to its highest

Kind: gap
Affects: `src/io/store.c`

A LOAD's lease pins one ring range, from the batch's lowest record to its
highest (`pin_range`). After a TRUNCATE and a re-append, the records of one
batch can lie far apart in the ring. The pin can then exceed the two-record
slack of decisions/tail-ring, and a STORE is held until the lease is
released. The core never makes a lease release wait on a STORE, so the hold
ends.

To close it: read such a batch cold when its records span more than the
slack, or pin each record's range separately.
