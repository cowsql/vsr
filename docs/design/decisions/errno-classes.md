# Classify listener and slot-clear errors as shortages, environment faults or programming errors

Governs: `src/io/errors.h`, `src/io/engine.c`, `src/io/engine.h`, `src/io/loop.c`, `src/io/link.c`, `src/io/store.c`, `tests/lib/uring_executor.c`, `include/vsr-io.h`, `tests/unit/engine_tables.c`

`vsr_io_errno_class(result)` in `src/io/errors.h` classifies a negative
errno. The engine uses the classification for listener setup (`SOCKET`,
`SETSOCKOPT` on Internet sockets, `BIND`, `LISTEN`), `ACCEPT` and the
`FILES_UPDATE` of -1 that clears an engine file slot.

| Class | Errnos | What follows |
| --- | --- | --- |
| shortage | `ENOMEM`, `ENOBUFS`, `EAGAIN`, `EBUSY`, `EINTR`, `EMFILE`, `ENFILE` | made again after the engine's backoff; not shown |
| environment | `EADDRINUSE`, `EADDRNOTAVAIL`, `EACCES`, `EPERM`, `EROFS`, `ENOSPC`, `EDQUOT`, `EIO`, `ENODEV`, `ENOENT`, `ENETDOWN`, `ENETUNREACH`, `ENONET`, `EHOSTDOWN`, `EHOSTUNREACH`, `ECONNREFUSED`, `ECONNRESET`, `ECONNABORTED`, `ETIMEDOUT`, `EPIPE`, `ESHUTDOWN`, and every errno in no list | made again after the engine's backoff; shown in `vsr_io_stats.waiting` until what failed succeeds |
| programming | `EINVAL`, `EBADF`, `EBADFD`, `EFAULT`, `ENOTSOCK`, `EOPNOTSUPP`, `ENOSYS`, `EAFNOSUPPORT`, `EPROTONOSUPPORT`, `ESOCKTNOSUPPORT`, `EPROTOTYPE`, `EDESTADDRREQ`, `EISCONN`, `EEXIST`, `ENXIO`, `ENAMETOOLONG`, `E2BIG`, `EOVERFLOW`, `ERANGE` | reported as fatal in `vsr_io_stats.failure` |

- Of these three classes, only a programming errno from one of those
  operations is fatal to the engine. An errno in no list counts as
  environment: it can't be shown to be a bug, and an operator sees it in
  the status.
- `ECANCELED` is no failure but a cancel the engine asked for. A record's
  owner handles it before it classifies.
- `EAGAIN` is `EWOULDBLOCK` and `EOPNOTSUPP` is `ENOTSUP` on Linux; the
  header names each once.

A submission or wait error belongs to the caller's driver; it is not
reported in engine `waiting` or `failure`. The Linux test driver uses the
classification for its enter calls and keeps programming errnos and errors
that prevent batch accounting. It explicitly treats a split linked chain
as sticky `-EIO`, even though the engine classifies an `EIO` completion
as an environment errno (see [Failure handling](../io/uring.md#failure-handling)).

Other record errors are handled by their owners:

- A link's records close the link and back its node off, whatever the
  errno (link.md "Failure handling").
- A stream's records end the stream.
- The store's and the snapshot module's file records keep the store's
  classes (decisions/store-waits-for-disk): a store fails one replica at
  worst. Its shortage class is this shortage list, so the two never
  disagree: `vsr_io_store_fault` answers SHORTAGE for every errno of it,
  and its no-room, unreadable-range and error classes are its own.
- A failed `PROVIDE` completion is fatal whatever its errno. The ring is
  sized for every slab, and the engine's group is registered from init to
  deinit. The append is not a kernel SQE, but the kit may have to query the
  kernel for the ring's head and report the query's errno
  (decisions/provided-ring-head). The engine cannot take the slabs back:
  no completion says which list a failed record carried once the next
  prepare has rewritten `io->provide_buffers`.

The engine's backoff: every retry waits `vsr_io_engine_backoff(io,
attempts)`, `connect_backoff_ns << min(attempts - 1, 4)` after its
`attempts`-th failure in a row, saturating below `VSR_NO_DEADLINE`: the
schedule a node's dials use (`VSR_IO_BACKOFF_MAX_SHIFT`). A success starts
it over. Each listener counts its own attempts, and slot clears count
retry rounds. A listener waits on its LISTEN
deadline, the slot clears on the CLEAR deadline.

`vsr_io_stats.waiting` reports a positive environment errno, or 0:
a listener's (lowest index first), else the slot clears'. A shortage is
never shown. The caller checks `vsr_io_stats.failure` for fatal engine
errors and decides how to respond.

Why:

- One `ENOMEM` on an `ACCEPT` stopped every replica on the engine. A
  shortage ends by itself, and an environment fault ends when an operator
  or the network acts; in both, a running engine with its replicas waiting
  is what they need.
- Only a programming error means that the engine's own state can't be
  trusted.

Rejected:

- Stopping on any errno not known to be transient: an unlisted errno, often
  new kernel behaviour, would stop every replica.
- Retrying programming errors too: a wrong record fails the same way for
  ever, in silence.
- Showing shortages in the status: they pass by themselves, and the status
  is for what an operator can act on.
- Separate lists per record kind: one written list is what was asked, and
  the store already shared its meaning of a shortage.
