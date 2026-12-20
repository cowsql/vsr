# An errno is a shortage, an environment fault or a programming error, and only the last stops the engine

Governs: `src/io/errors.h`, `src/io/engine.c`, `src/io/engine.h`, `src/io/loop.c`, `src/io/link.c`, `src/io/store.c`, `tests/lib/uring_executor.c`, `include/vsr-io.h`, `tests/unit/engine_tables.c`

One written classification decides what an errno does to the engine as a
whole. `vsr_io_errno_class(result)` in `src/io/errors.h` takes a negative
errno; the header includes nothing of the engine, so an executor uses it too.

| Class | Errnos | What follows |
| --- | --- | --- |
| shortage | `ENOMEM`, `ENOBUFS`, `EAGAIN`, `EBUSY`, `EINTR`, `EMFILE`, `ENFILE` | made again after the engine's backoff; not shown |
| environment | `EADDRINUSE`, `EADDRNOTAVAIL`, `EACCES`, `EPERM`, `EROFS`, `ENOSPC`, `EDQUOT`, `EIO`, `ENODEV`, `ENOENT`, `ENETDOWN`, `ENETUNREACH`, `ENONET`, `EHOSTDOWN`, `EHOSTUNREACH`, `ECONNREFUSED`, `ECONNRESET`, `ECONNABORTED`, `ETIMEDOUT`, `EPIPE`, `ESHUTDOWN`, and every errno in no list | made again after the engine's backoff; shown in `vsr_io_stats.waiting` until what failed succeeds |
| programming | `EINVAL`, `EBADF`, `EBADFD`, `EFAULT`, `ENOTSOCK`, `EOPNOTSUPP`, `ENOSYS`, `EAFNOSUPPORT`, `EPROTONOSUPPORT`, `ESOCKTNOSUPPORT`, `EPROTOTYPE`, `EDESTADDRREQ`, `EISCONN`, `EEXIST`, `ENXIO`, `ENAMETOOLONG`, `E2BIG`, `EOVERFLOW`, `ERANGE` | stops the engine: `vsr_io_stats.failure`, which `vsr_io_run` returns |

- Only the programming class stops the engine. An errno in no list counts
  as environment: it can't be shown to be a bug, and an operator sees it in
  the status.
- `ECANCELED` is no failure but a cancel the engine asked for. A record's
  owner handles it before it classifies.
- `EAGAIN` is `EWOULDBLOCK` and `EOPNOTSUPP` is `ENOTSUP` on Linux; the
  header names each once.

The classes apply wherever an errno would otherwise stop the engine or lose
records:

1. a listener's setup chain (`SOCKET`, `BIND`, `LISTEN`) and its `ACCEPT`;
2. the clear of an engine file slot, the `FILES_UPDATE` of -1;
3. a submission: `submit_and_wait` returning an errno;
4. the Linux test driver's enter calls, where a programming errno is
   sticky; an error that prevents batch accounting or a fatal split is
   also sticky (io/uring.md "Failure handling").

Elsewhere nothing changes, and nothing else stops the engine:

- A link's records close the link and back its node off, whatever the
  errno (link.md "Failure handling").
- A stream's records end the stream.
- The store's and the snapshot module's file records keep the store's
  classes (decisions/store-waits-for-disk): a store fails one replica at
  worst. Its shortage class is this shortage list, so the two never
  disagree: `vsr_io_store_fault` answers SHORTAGE for every errno of it,
  and its no-room, unreadable-range and error classes are its own.
- A failed `PROVIDE` is fatal whatever its errno. It is the executor's own
  work, never a kernel operation: the ring is sized for every slab and its
  group is registered from init to deinit, so only a bug fails it. Nor
  could the engine take the slabs back: no completion says which list a
  failed record carried once the next prepare has rewritten
  `io->provide_buffers`.

The engine's backoff: every retry waits `vsr_io_engine_backoff(io,
attempts)`, `connect_backoff_ns << min(attempts - 1, 4)` after its
`attempts`-th failure in a row, saturating below `VSR_NO_DEADLINE`: the
schedule a node's dials use (`VSR_IO_BACKOFF_MAX_SHIFT`). A success starts
it over. Each source counts its own attempts: each listener, the slot
clears, the ready-made loop's submissions. A listener waits on its LISTEN
deadline, the slot clears on the CLEAR deadline.

The status: `vsr_io_stats.waiting`, in place of the struct's `reserved`
word so that its size stays, is the errno, positive, of an environment
failure the engine waits out, or 0. Of several, `vsr_io_engine_waiting`
gives a listener's (lowest index first), else the slot clears', else the
ready-made loop's last refused submission. It stays until what failed
succeeds. A shortage is never shown.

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
