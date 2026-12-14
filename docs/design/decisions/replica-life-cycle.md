# A replica is OPENING until its first STATUS, RUNNING from it, and STOPPED at the STATUS that reports its core stopped

Governs: `src/io/replica.c`, `src/io/engine.c`, `src/io/loop.c`, `include/vsr-io.h`
Formerly: io-design 130

- `vsr_io_attach` copies the members, the seed and the path (1 to 4095
  bytes), and refuses a cluster id another attached replica uses.
- A replica is OPENING until its first STATUS, RUNNING from it, and
  STOPPED at the STATUS that reports the core STOPPED.
- From a STOP on, the replica no longer resolves for inbound MESSAGEs,
  which are dropped and counted, or for served files, which are
  NOT_FOUND. REQUESTs queued before the STOP are refused by the stopping
  core and dropped, their leases returned. `vsr_io_submit` refuses what
  the caller submits after it (decisions/caller-event-rings).
- Each STATUS op carries its own copy of the status in its ring entry,
  valid until the next `vsr_io_complete`, `vsr_io_poll` or
  `vsr_io_submit` (decisions/ready-made-loop).
- `vsr_io_detach` is `EBUSY` while a forwarded op in the ring names the
  replica, while the store holds packed bytes not yet written, or while a
  deferred completion waits, besides the in-flight writes of
  decisions/detach-and-close.
- `vsr_io_replica_core` still returns the core after detach, for
  `vsr_deinit`.

Why: A stopping replica must reach STOPPED with nothing outstanding
(`vsr.h`), and new MESSAGEs or served streams would keep it busy or delay
detach without end. A copy per STATUS keeps an earlier STATUS the caller
has not consumed from changing under it. A forwarded op still in the ring
names a replica pointer, which detach would leave dangling.

Rejected:

- Refusing MESSAGEs at the link: the link module does not know a replica
  stops.
- One status buffer per replica: the next poll overwrites it while it is
  still unread.
- Detaching with ops in the ring: their `replica` would dangle.
