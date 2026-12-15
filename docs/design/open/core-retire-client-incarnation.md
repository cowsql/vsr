# A client incarnation can never be retired

Kind: gap
Affects: `include/vsr.h`, `src/protocol.c`, `src/io/store.c`

The contract keeps every client incarnation's latest completed record
forever, through checkpoints and reconfiguration, and provides no deletion
(`struct vsr_client_record` in `include/vsr.h`). The client table and every
checkpoint therefore grow with the number of incarnations ever seen. The
core itself sets no bound: its request types are COMMAND, RECONFIGURE,
CHECK_EPOCH and the internal NOOP, and none removes a record. The I/O
host's store option `max_clients` (`include/vsr-io.h`) bounds the growth
only by refusing new incarnations: once the store's client table is full,
`vsr_io_submit` leaves a new incarnation's REQUEST unconsumed with
`ELIMIT`, and the caller answers `LIMIT`.

A logged request that retires an incarnation on a clean client disconnect
would bound it further, so the store could drop its record.
