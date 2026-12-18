# engine-shortage: keep running when the kernel refuses memory, files or network

Draft for goal 442 (the request is `goals.md` "engine-shortage"). It closes
`open/engine-submit-failure`, `open/uring-midbatch-flush-errors`,
`open/engine-file-slots-undercounted`, `open/engine-failed-slot-clear`,
`open/link-dial-no-entry-queue`, `open/link-connect-no-timeout`,
`open/link-accept-flood-orphans` and `open/engine-run-drops-elimit`.

Each change moves its part of this draft into the design tree
(`docs/design/`), as DESIGN.md says, and deletes the open records it closes.
The shapes the changes share are in `contracts.md`; they bind while the goal
runs.

## 1. The three errno classes

Today an ACCEPT that ends with `ENOMEM` sets `vsr_io_stats.failure`, and the
engine and every replica on it stop. One written classification now decides
what an errno does to the engine as a whole. It lives in one header,
`src/io/errors.h`, and in the decision record `decisions/errno-classes`.

| Class | Errnos | What follows |
| --- | --- | --- |
| shortage | `ENOMEM`, `ENOBUFS`, `EAGAIN`, `EBUSY`, `EINTR`, `EMFILE`, `ENFILE` | made again after the engine's backoff; not shown |
| environment | `EADDRINUSE`, `EADDRNOTAVAIL`, `EACCES`, `EPERM`, `EROFS`, `ENOSPC`, `EDQUOT`, `EIO`, `ENODEV`, `ENOENT`, `ENETDOWN`, `ENETUNREACH`, `ENONET`, `EHOSTDOWN`, `EHOSTUNREACH`, `ECONNREFUSED`, `ECONNRESET`, `ECONNABORTED`, `ETIMEDOUT`, `EPIPE`, `ESHUTDOWN`, and every errno in no list | made again after the engine's backoff; shown in `vsr_io_stats.waiting` until what failed succeeds |
| programming | `EINVAL`, `EBADF`, `EBADFD`, `EFAULT`, `ENOTSOCK`, `EOPNOTSUPP`, `ENOSYS`, `EAFNOSUPPORT`, `EPROTONOSUPPORT`, `ESOCKTNOSUPPORT`, `EPROTOTYPE`, `EDESTADDRREQ`, `EISCONN`, `EEXIST`, `ENXIO`, `ENAMETOOLONG`, `E2BIG`, `EOVERFLOW`, `ERANGE` | stops the engine: `vsr_io_stats.failure`, which `vsr_io_run` returns |

- Only the programming class stops the engine. An errno in no list counts as
  environment: it can't be shown to be a bug, and an operator sees it in the
  status. (The request: "programming error (alone stops the engine)".)
- `ECANCELED` is no failure but a cancel the engine asked for. A record's
  owner handles it before it classifies.
- `EOPNOTSUPP`/`ENOTSUP` and `EAGAIN`/`EWOULDBLOCK` are one value each on
  Linux; the header names each once.

### Where the classes apply

At every place where an errno today stops the engine or loses records:

1. a listener's setup chain (`SOCKET`, `BIND`, `LISTEN`) and its `ACCEPT`
   (section 6);
2. an engine file slot's clear, the `FILES_UPDATE` of -1 (section 5);
3. a submission, `submit_and_wait` returning an errno (sections 3 and 4);
4. the io_uring executor's own enter calls: which of their errnos are sticky
   (section 3).

Elsewhere nothing changes, and nothing else stops the engine:

- A link's records close the link and back its node off, whatever the errno
  (link.md "Failure handling"), except a RECV's `-ENOBUFS`, which waits for
  the buffer pool (io/data-path.md), and an ACCEPT's `-ECONNABORTED`, which
  is re-armed at once.
- A stream's records end the stream.
- The store's and the snapshot module's file records keep the store's classes
  (decisions/store-waits-for-disk): a store fails one replica at worst. The
  store's shortage class becomes this shortage list, so the two never
  disagree: `vsr_io_store_fault` answers SHORTAGE for every errno of it, and
  its room, range and error classes stay as they are. (Before: `ENOMEM`,
  `EAGAIN`, `EMFILE`, `ENFILE`; `ENOBUFS`, `EBUSY` and `EINTR` now wait too.)
- A failed `PROVIDE` stays fatal whatever its errno. It is the executor's own
  work, never a kernel operation; the ring is sized for every slab and its
  group is registered from init to deinit, so only a bug fails it. Nor could
  the engine take the slabs back: no completion says which list a failed
  record carried once the next prepare has rewritten it.

### The engine's backoff

Every retry of section 1 waits `connect_backoff_ns << min(attempts - 1, 4)`
after its `attempts`-th failure in a row: the schedule a node's dials use
(`VSR_IO_BACKOFF_MAX_SHIFT`). A success starts it over. Each source counts its
own attempts: each listener, the slot clears, the ready-made loop's
submissions.

### The status

`vsr_io_stats.waiting`, in place of the struct's `reserved` word so that its
size stays, is the errno, positive, of an environment failure the engine
waits out, or 0. Of several: a listener's (lowest index first), else the slot
clears', else the ready-made loop's last refused submission. It stays until
what failed succeeds. A shortage is never shown.

## 2. Deadlines

Two kinds join the deadline set, after CAPTURE, so that the existing handles
keep their numbers (decisions/deadline-tie-break):

- `VSR_IO_DEADLINE_LISTEN`, one handle per listen address: a listener's
  retry. The poll dispatches it to `vsr_io_links_deadline`.
- `VSR_IO_DEADLINE_CLEAR`, one handle: the failed slot clears' retry. The
  poll dispatches it to the engine.

## 3. The executor reports what it took

`submit_and_wait` takes a new out parameter, `uint32_t *taken`, after
`count` (contracts.md). NULL is allowed for a caller that doesn't need it.

- **0**: every record was taken (`*taken == count`), then the wait ran as
  before.
- **A negative errno** comes with `*taken`, the records taken, counted from
  the batch's start. Records `[0, *taken)` were taken and complete as the
  contract says. The others weren't: they produce no completion and had no
  effect. A call that fails doesn't wait.
- **PROVIDE records** run before the others reach the kernel, wherever they
  sit. So when `*taken > 0`, every PROVIDE of the batch has run and counts as
  taken; when `*taken == 0`, none has. A chain is taken whole or not at all,
  so `*taken` never ends inside one.
- **Sticky failures** (uring invariant 10) are programming-class errnos only.
  A shortage or environment errno is returned once, with what was taken, and
  the next call tries again.
  As built, one exception: in a batch that outsizes the SQ (a chain longer
  than the SQ, or PROVIDE NOPs plus the first chain more than it), a flush's
  shortage errno is kept, since only that keeps `*taken` true. It is a known
  limit in `io/uring.md`; a loop meeting it retries with backoff and never
  stops.

The io_uring executor:

- Refusals before anything is written (a `UINT64_MAX` `user_data`, `want`
  above the CQ size, a sticky failure) return with `*taken == 0`.
- It makes room for the wake poll, the batch's first chain and the NOPs of
  failing PROVIDEs before it runs any PROVIDE. When that fails, nothing ran
  and `*taken == 0`.
- A mid-batch flush that fails with a shortage or environment errno, or
  leaves the SQ short without `SQPOLL` (`-EBUSY`), or an `SQ_WAIT` that fails
  with one of them: placing stops, the records placed stay in the SQ and count
  as taken (the next call's enter submits them), and the call returns the
  errno. A programming errno there is sticky, as before.
- The batch's last enter and the waits keep their rule: `-EAGAIN` and
  `-EBUSY` return 0 (every record is in the SQ; completions must be reaped
  first), `-EINTR` and `-ETIME` loop. Another shortage or environment errno is
  returned with `*taken == count`. A programming one is sticky.
- `reap`'s enter: a programming errno is sticky; any other is ignored, and
  `reap` copies what the CQ holds.

The simulation's executor takes all or nothing: `*taken` is `count`, or 0
when it refuses the batch.

The faulty wrapper reports `min(inner taken, count)` and remembers, and
counts as shortened, only the records taken.

As built, an `SQ_WAIT` failing under `SQPOLL` follows the rule above but has
no test: the SQ fills there only when the SQ thread falls behind, which no
test can make happen reliably.

## 4. The loop offers the rest again

The iteration `include/vsr-io.h` documents, and `vsr_io_run`, gain one rule.
When `submit_and_wait` returns an errno:

1. **programming:** `vsr_io_stats.failure` takes it and `vsr_io_run` returns
   it, as today. A caller's own loop stops.
2. **otherwise:** the records not taken are kept, less the PROVIDE records
   that ran (section 3). The loop then makes one call with no records, `want`
   1 and the deadline `now + backoff` (section 1), which ends at the first
   completion, a wake or the deadline. The next iterations reap, complete,
   poll and submit events as usual, but don't prepare, nor call the `prepare`
   hook, until the kept records are taken: each call offers them first and
   alone. An environment errno is in `vsr_io_stats.waiting` until a call takes
   every record.

Why no prepare meanwhile: the engine's `PROVIDE` record points at
`io->provide_buffers`, which each prepare rewrites. A record kept back is
otherwise only delayed. Every module waits for its record's completion before
it reuses what the record names (link invariant 11, engine invariant 12), and
a record a module no longer wants (a link closed while its CONNECT waited) is
cancelled by the teardown that a later prepare emits after it.

`io_world`'s own loop follows the same rule.

### The refused-event hook

`struct vsr_io_hooks` gains, at its end, `void (*refused)(void *ctx, const
struct vsr_io_event *event, int status)`. `vsr_io_run` calls it for each
event that `vsr_io_submit` refuses with `EINVAL` or `ELIMIT`, before it drops
the event and counts it in `events_rejected`. A STREAM_OPEN refused `ELIMIT`
(no free stream or link) is the case that needs it: its requester learns to
retry. NULL keeps today's behaviour.

## 5. Engine file slots

### The stores' slots are set aside

Of the engine's `file_slots`, `2 * limits.replicas` are the stores': each
attached replica's store opens its directory and its log in them, and nothing
else may take them. Every other user (listeners, links, streams, the snapshot
module's files, a store's read of a clients file) takes from the rest.

- The engine counts the slots in use by the stores and by the others. A slot
  counts from its allocation until it is back on the free list, its clear
  included. An allocation by any other user fails when the others would then
  hold more than `file_slots - 2 * limits.replicas`. So a store always finds
  a slot, except while a detached replica's slots are still being cleared.
- `vsr_io_layout`'s minimum is unchanged: `2 * replicas + listen_count +
  links + streams`. Its two per replica are now the stores' own.
- The request names the log's slot. The directory's is set aside too: the
  store opens it just before the log and holds it as long, so a directory that
  waits for a slot holds the log back the same way.
- What stays shared: the snapshot module's files compete with listeners,
  links and streams for the rest. At the minimum they can still take a slot a
  link's takeover needs (it closes `-ENFILE` and redials) or a stream's
  (refused `RETRY`). The change records that as an open problem of its own,
  `open/engine-snapshot-files-share-slots`: raising the minimum by the
  snapshot module's most is the other way out, and the request chose this
  one.

### A failed clear is done again

`vsr_io_engine_files_complete` frees the slot only when its clear succeeded
(result 1). A failed clear (a result below 1; 0 counts as `-EINVAL`):

- programming: `vsr_io_stats.failure`;
- otherwise: the slot stays off the free list, still counted in use, and its
  clear is queued again. The queued clears wait for the engine's backoff (the
  CLEAR deadline) before a prepare emits them. The clears' `attempts` count
  rounds in a row, not single failures: clears failing in one round wait one
  backoff, armed when the round's first clear fails, and the count resets
  once no failed clear is left. An environment errno is shown in
  `vsr_io_stats.waiting`. Close waits for them (engine invariant 12).

Engine invariant 11 becomes: a file slot returns to the free list only empty:
never installed, closed with `FIXED_FILE`, or, when it may still hold a file,
once a `FILES_UPDATE` that empties it succeeds.

## 6. Listeners

### Classes

A listener's failure is classified (section 1):

- **During setup** (the chain `SOCKET`, `BIND`, `LISTEN` and its first
  `ACCEPT`, or no engine file slot for the socket, which is `ENFILE`):
  shortage and environment errnos make the whole setup again after the
  engine's backoff, from a new `SOCKET`. The failed chain's slot is cleared
  (`vsr_io_engine_slot_clear`), and the retry allocates one. Programming stops
  the engine.
- **A later ACCEPT** that ends with an error: shortage and environment arm
  the ACCEPT again after the backoff, on the same socket. `ECONNABORTED` (a
  peer gone before the accept) and `ECANCELED` re-arm without a backoff, as
  today. Programming stops the engine.
- As built (task 632): any error of a setup chain, its ACCEPT's included, is
  a setup failure; so `ECONNABORTED` on the chain's first ACCEPT makes the
  whole setup again after the backoff and shows in `waiting`. Only a later
  ACCEPT re-arms at once on it.
- An environment errno is the listener's `waiting` until its next setup or
  ACCEPT succeeds. A success resets its backoff.
- The LISTEN deadline (section 2) ends the wait. While it runs the listener
  has no record in flight.

### One ACCEPT at a time, only with a free link entry

The ACCEPT is no longer multishot. A listener arms one ACCEPT, which delivers
one connection, and arms the next only at a prepare that finds a link entry
free and no accepted descriptor waiting in `orphans` for its CLOSE. A setup
that finds no free entry ends its chain at `LISTEN`, without `SKIP_SUCCESS`,
and the listener arms its ACCEPT later. Meanwhile the kernel's backlog holds
the connections.

So at most one accepted descriptor per listener can find no entry (a dial took
the last one between arming and completion), and `orphans` never holds more
than `VSR_IO_LISTENERS_MAX` (8) of its 16. The leak of
`open/link-accept-flood-orphans` can't happen; the code asserts the bound
instead of forgetting a descriptor.

Rejected:

- Keeping the multishot ACCEPT and cancelling it when the table fills:
  accepts still race the cancel, so the orphan table would need a bound the
  kernel doesn't give.
- Sizing `orphans` to the completion batch: a caller's own loop may reap any
  number of completions between two prepares.

## 7. Dials

### A dial has its own timeout

`vsr_io_options` gains `dial_timeout_ns`, after `handshake_timeout_ns`: the
longest a dial may take, from its link's entry into CONNECTING until
ESTABLISHED. 0 takes `handshake_timeout_ns`. `vsr_io_layout` checks it like
the other durations.

- A dialed link's LINK deadline is armed at the dial, `dial_timeout_ns` on.
  Its handshake's start arms it at the earlier of that and
  `handshake_timeout_ns` on. A link still pending at its deadline closes with
  `-ETIMEDOUT`, as at a handshake's timeout today. Accepted and adopted links
  keep their rule.
- So once a fault ends, a node's links come back within `dial_timeout_ns`
  plus the longest backoff (`connect_backoff_ns << 4`), plus the time a dial
  that meets no fault takes: the dial under way ends by its deadline, and the
  next comes at most a backoff later.

### A dial that finds no link entry

It backs the node off with `-ENFILE`, as now, and completes the node's
unstarted SENDs RETRY (`node_queue_drop` of the unstarted messages, as the
DIAL deadline does for a caller-dialed node). Messages that a lost link's
kernel may still read wait for their NOTIFs, as elsewhere. The rule "a SEND
completes RETRY once its node is unlinked" then holds.

## 8. Tests

One test per line of the request, in the change that builds the line, and one
sweep at the end:

- classes: `tests/unit/engine_tables.c`, every listed errno and an unlisted
  one;
- the executor's `taken`: `tests/integration/executor_conformance.c` over
  both executors, and the wrappers' own tests;
- the loop and the hook: `tests/unit/engine.c`;
- the file slots: `tests/unit/engine.c` or `tests/unit/engine_tables.c`;
- listeners and dials: `tests/unit/link.c`;
- the sweep: `tests/integration/kernel_refusals.c`, over `io_world` in the
  simulation. For each errno of the shortage and environment lists, on the
  engine's records (listener, link and slot-clear records of every node) and,
  apart, on the submissions of one node and then of every node, for a span:
  no engine stops, and once the fault ends the group commits a new request.
  For faults on the dial side, every node's peer links are ESTABLISHED again
  within `dial_timeout_ns + (connect_backoff_ns << 4)`, plus a stated margin
  for one dial's round trips, from the fault's end. With every listener
  failing too, a listener's own backoff comes first and the bound adds it.
  `io_world`'s record faults change only counted completions (task 632): a
  setup chain's errno lands on its ACCEPT, the one counted record, not on
  `SOCKET`, `BIND` or `LISTEN`; the unit tests in `tests/unit/link.c` pin
  those records' errnos.
  As built (task 634): records fail in the kernel before they run
  (`IOW_FAIL_CHAINED`, now for any record), so the setup's own records are
  hit too. Three departures: a teardown's records (slot kind SHUTDOWN) and an
  ACCEPT's `-ECONNABORTED` fail only after they ran, and `-ENOBUFS` leaves
  RECVs out, since each refused before it ran is re-armed at once, forever;
  a teardown whose SHUTDOWN and CANCEL are both refused leaves its link
  CLOSING for good, recorded as `open/link-teardown-refused`. A third relink
  case, every node isolated, pins the dial-timeout term of the bound.
