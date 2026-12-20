# Detach and close wait for the replica's and engine's work to drain

Governs: `src/io/engine.c`, `src/io/engine.h`, `src/io/replica.c`, `include/vsr-io.h`
Formerly: 49

`vsr_io_detach` returns `EBUSY` until the STATUS op that reports the
replica STOPPED, and while a record of the replica is in flight: a store
write, flush, superblock write, file operation, cold read or recovery
read, or a file operation of the snapshot module. It is also
`EBUSY` while the snapshot module serves, writes or reads a clients file,
while a forwarded op in the ring names the replica, while the store holds
packed bytes not yet written, or while a deferred completion waits
(decisions/replica-life-cycle).

`vsr_io_close` is `EBUSY` while a replica is attached. It cancels
listeners and receives, closes links and streams, and reports `closed`
when every slot is free, every listener and link is FREE, and no orphaned
accepted descriptor, stream or slot clear is left. A successful ACCEPT that
races cancellation still needs a CLOSE and its completion. Close may shut
the links and streams down in either order: a stream whose link the close
shuts ends CANCELLED like one the stream shutdown ends
(decisions/stream-early-ends). An engine file slot given back while it may
hold a file is free only once a `FILES_UPDATE` emptied it, and the closing
engine waits for those records, a failed one's retry included
(decisions/link-descriptor-takeover).

Why: Nothing is torn down under an in-flight kernel operation.

Rejected: Synchronous teardown: it would free memory and descriptors that
in-flight kernel operations still use.
