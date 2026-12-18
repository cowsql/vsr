# An open waits for resources without limit, and gives up a range after 4 reads

Governs: `src/io/store.c`, `src/io/store.h`, `src/io/snapshot.c`, `include/vsr-io.h`, `tests/unit/store.c`, `tests/unit/snapshot.c`

While a store opens, the errno of a file operation decides what follows
(the table in docs/design/io/store-open.md "Shortages and errors"):

- An errno of the engine's shortage list (decisions/errno-classes),
  `ENOSPC` and `EDQUOT`: the same operation again, without limit. A creation starts over until its file has
  its name.
- A read that fails with a media error or comes back short: the same range 4
  times in all, then it is damage.
- Anything else fails the open.

The delay before an operation is made again doubles from 10 ms to 1 s.
`vsr_io_store_status.waiting` shows the errno. A replica that is stopping
ends the open at its next wait.

Why:

- A shortage says nothing about the log, and it ends. To call it damage
  would set a good log aside; to fail would need an operator for something
  that heals itself.
- A log set aside keeps its full size, so a disk sized for one log has no
  room for a second. The node waits, and goes on when somebody makes room.
- The kernel and the device retry a bad sector on their own. The delays add
  70 ms over the 4 reads, for a path that flaps.
- An unreadable range can hold the greatest acknowledged sequence, so no
  part of the log can be trusted after it, not even past the chain.

Rejected:

- A limit on the shortages, with a failure after it: the same shortage then
  ends a node that a longer wait would have saved.
- Taking `EIO` for damage at once: one flapping path would cost a whole
  recovery from the peers.
- Skipping an unreadable range in a sweep: it may hide the floor
  (decisions/durable-floor).
- Options for the delays and the tries: nobody has needed another value.
- Retrying every errno: `EACCES` or `EROFS` needs an operator, who is better
  served by a failure than by a node that waits in silence.
