# A LOAD whose records are in the tail ring passes a cold read

Governs: `src/io/store.c`, `src/io/store.h`, `include/vsr-io.h`, `tests/unit/store.c`, `tests/integration/full_disk.c`

A LOAD whose records are all in the tail ring when the store looks at it is
answered as soon as a lease and a slab are free, whatever is ahead of it in
the queue: a cold read in flight, or one that waits out a failure
(decisions/store-waits-for-disk). An empty result passes the same way.

- The cold LOADs keep their FIFO order among themselves. At most one cold read
  is in flight, and the next goes out only once the cold LOAD ahead completed.
- A LOAD resolved hot whose records left the ring before it was built is a
  cold one from then on, in the cold order: by its place in the queue.
- The core matches each completion by its operation ID and relies on no order
  between LOADs.
- The queue stays one ring of `operations` loads. A LOAD answered from its
  middle is taken out and the loads behind it close up; each keeps its block of
  record references, which moves with it.

Why: the core loads a client's record for every request and log entries for
every lagging peer. With the records in memory none of that needs the disk,
so a replica whose disk can't read still answers what it holds, and a read
that hangs holds only the LOADs that need the disk.

Rejected:

- One queue per kind: a client's record can be cold too.
- Answering cold LOADs out of order: no gain, one read is in flight anyway.
- Marking an answered LOAD done and freeing its slot only once it reaches
  the head: the slots of the hot LOADs answered behind a read that hangs would
  fill the queue.
