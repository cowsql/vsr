# Real clients in the seeded I/O scheduler

The draft of goal random-io-clients (goals.md). As the changes land, what
lasts moves into `docs/design/iocluster.md`, `docs/design/harnesses.md`
and the open records. The shapes the changes share are in
[contracts.md](contracts.md).

## Purpose

`tests/fuzzy/iocluster` gains a family under flag `256` (`IOC_LIBRARY`,
the flag open/test-io-cluster-scheduler keeps for clients). It runs client
programs built on `include/vsr-client.h`, which no test has yet run
against real engines. They issue key-value commands of `examples/kv.c` to
the group through their lanes, read through linearizable and causal
barriers, and crash with and without their saved state. What they observe
is checked key by key for linearizability, with a stated bound on open
operations, and every request executes at most once across retries,
redirects and client restarts.

## 1. The application: kv in io_world

- io_world takes a pluggable application, `iow.application`, a
  `struct mem_application` (`tests/lib/memory_cluster.h`) such as
  `kv_application`. NULL keeps the digest application, so every other test,
  and every iocluster profile without flag `256`, is unchanged (iocluster.md
  invariant 2).
- With an application set, each replica holds its state (`app->state`). The
  state is created at attach and reset wherever the digest is reset: at a
  genesis INSTALL, and at a crash, since the process's memory is gone. It is
  destroyed at detach and close.
- APPLY still folds every COMMAND into the digest, so W1 and W2 are
  unchanged. Each entry's result is the application's: `apply` runs with a
  capacity of the replica's `result_bytes`, at most `IOW_RESULT_MAX`, and
  its return value is the result's code. Every entry goes to `apply`, as
  memory_cluster's host does; kv gives control entries empty results.
- W3 with an application: every reply to one (cluster, client, number)
  carries the same op, code and result bytes. The reply record keeps a
  64-bit hash of the code and bytes. Comparing the result with the digest
  is the digest application's check only.
- Snapshots: CAPTURE takes `capture`'s image and registers it in the world
  under (cluster, checkpoint id), where it stays, unchanged, until
  `iow_close`. No app has a copy of its own: the W7 record says which images
  an app holds, and a CAPTURE or a FETCH marks them there. A fetch over a
  caller stream still carries its pattern, which stands for the image's
  transfer, and marks the image held once the stream has ended whole.
  INSTALL checks the record, then calls `install` with the registered
  image, or `reset` at genesis.
  Images follow W7 exactly as the digest does: a crash drops the ones that
  no SNAPSHOT_SYNC made durable, and `iow_image_fault` still fails an
  INSTALL. The manifest still carries the digest, and INSTALL still checks
  it against the history.
- READ_READY: the application is at `fence.applied`, since vsr.h
  serializes fences with APPLY. io_world checks this, as CAPTURE does, and
  shows the fence to `iow.read_ready` before it completes the op, so that
  a test can read the state there.
- Why a seam in io_world and not a second state machine in iocluster: the
  replies must carry kv's results for clients to observe them, and kv's
  images must go through CAPTURE, FETCH and INSTALL to be tested.
  Rejected: images in the manifest, which is 64 bytes in iocluster, while
  kv's images reach about 1.5 KiB.

The base's own clients keep running under flag `256`. Their commands, an
8-byte little-endian number followed by a pattern, never change the kv
map. The text kv reads ends at the number's first zero byte, which comes
within its 8 bytes. The shortest command that changes the map, `del k`, is
five bytes, so it would take a number of at least 2^32, and the base's
numbers stay far below that. kv answers them with an error and leaves every
key alone. The family's model relies on this and says so.

## 2. Client programs (flag 256)

The family is `tests/fuzzy/iocluster_clients.c`, one line of the family
table. Its configure draws, in this order: the programs, `P`, 1 to 3; the
lanes per program, `L`, 1 to 2, so at most 6 lanes; the keys, `K`, 2 to 6,
named `k0` to `k5`; the request timeout, 1 to 4 view timeouts. The backoff
is `retry_ns`, capped at 8 view timeouts. The store's `max_clients`
becomes `IOC_CLIENTS + IOC_INCARNATIONS`, 8 + 16.

- **A program** is one `vsr_client` arena (`vsr_client_layout`, `init`),
  seeded with the group's membership (epoch 0, members 1 to n, all full),
  together with its saved state: the last exported image and the bodies of
  its pending lanes.
- **Incarnations** are `iow_client(n)` for n from `IOC_CLIENTS + 1`. Each
  opened lane takes a new n, never reused, and a run has at most
  `IOC_INCARNATIONS` of them. Their `lo` keeps them apart from the base's
  clients (1 to 8) in the history and in `iow_check_answers`, which needs
  `lo` below 64.
- **Requests**: one per idle lane, a COMMAND whose body is kv text on one
  drawn key: `set kN v<lo>.<number>` (weight 4, so every value written is
  unique), `incr kN` (2), `del kN` (1), `get kN` (1).
- **Saving**: the image is exported and saved, with the pending bodies,
  after the lanes open, after every `vsr_client_begin` before the attempt is
  sent (vsr-client.h "Persistence"), and after a DONE one time in two.
- **Transport**: an attempt goes to its target's member if that member is
  up (`iow_submit_request`); otherwise it is lost. `VSR_NO_REPLICA` sends
  to a drawn member that is up. One send in 16 is lost; one in 16 also goes
  to another drawn member that is up; one reply in 16 is lost. The
  library's deadlines bring the retries. A member whose engine has a quarter
  of its `events` waiting takes nothing from the programs, so their sends are
  lost: the world's loop can otherwise hold a COMPLETE behind a request that
  waits for it (open/run-loop-completion-behind-requests). Replies are queued, with their
  arrival time, as the `iow.reply` hook sees them, and fed to the library
  between rounds, never inside the hook.
- **Reads**: a program has at most one read open. It draws linearizable or
  causal, and `vsr_client_read` gives the barrier and the target; a
  linearizable read with no known primary becomes causal. The deadline is
  the world's time plus 1 to 8 view timeouts; a node's clock offset only
  changes when the read is refused. At READ_READY the program reads its key
  from the replica's kv state and feeds `fence.applied` to
  `vsr_client_observe`. The read is dropped on a refusal (NOT_PRIMARY,
  BUSY, NEW_EPOCH, TIMEOUT), on a crash of its member or of the program, or
  after 32 view timeouts with no answer. A read never answered constrains
  nothing.
- **A program crash with saved state** drops the arena, every queued reply
  and every reply still to come to what the dead process sent, as on a closed
  connection; a new arena imports the saved image. Each DETACHED lane is resumed
  with its saved body three times in four, and otherwise queried
  (`vsr_client_query`, `iow_client_query`). A query's IGNORE leads to a
  resume next. An open operation stays the same operation in the history.
- **A program crash without saved state** opens `L` new incarnations in a
  new arena. The requests the old lanes had pending are abandoned: they
  stay open to the end of the history. It is drawn only while the
  abandoned budget (`IOC_ABANDONED`, 3 per run) and the incarnation budget
  allow it.
- **Actions**, by weight, each 0 when it can't be taken: begin a request on
  an idle lane (6); a read (2); a crash with saved state (1); a crash
  without (1). Each lane's traffic (queued replies, `vsr_client_time`
  retries, resumes and queries) moves between the world's rounds, through
  the family's drive hook. That hook is called in every step's span and in
  every wait of the end phase. Profiles with no drive hook keep
  `iow_run_for`, so their schedules don't change.
- **End phase**: no program crashes, and every DETACHED lane is resumed.
  I6 also waits until each lane's open request is answered and one more
  request of each lane is answered.

## 3. The bound on open operations

At most `IOC_OPEN_MAX`, 12, operations are open at once in the history:
one request per lane (6), one read per program (3), and the abandoned
requests (3), which stay open to the end. The checker's window,
`LIN_WINDOW`, is 16 per key, above that bound. The checker refuses a key
that passes its window, and the family CHECKs its own bound each time it
begins an operation. The header prints `P`, `L`, `K` and the bound.

## 4. Oracles

These are added to iocluster.md's:

- **I1** covers every incarnation, the base's and the lanes'. No request is
  at two ops of the history, each incarnation's numbers rise along it, and
  each answer names its op. This is "at most once" across retries and
  redirects (the same identity) and across restarts with saved state (the
  same incarnation). A restart without saved state opens new incarnations;
  the abandoned request may still execute, once.
- **I8 Lanes never fail.** No outcome is FAILED (INVALID, LIMIT or
  STALE_REQUEST). Every status that answers a lane or a query is one that
  vsr-api.md allows such a client. A DONE's op holds the lane's request in
  the history. A second DONE of one request, from a resume after a DONE
  that wasn't saved, carries the same op, code and result.
- **I9 Reads see the history.** Each READ_READY's `applied` is at least its
  barrier's `min_op`. The value read is the key's value in the history at
  that op. The family gets it by replaying the history's library requests
  through kv on that key, each with the body its program began.
- **I10 Linearizable keys**, checked once after the last I6. The history of
  every key is linearizable under kv's semantics (`tests/lib/linearize`).
  That history holds the key's requests, the abandoned ones left open, and
  its linearizable reads as `get` operations. Invocation is the world's time
  at `vsr_client_begin` or at the read's submission. Response is the
  reply's arrival time or the READ_READY's. A request settled by a query
  has its result when the CLIENT_STATE carries one, and an unknown result
  otherwise. Causal reads are checked by I9 alone, since they aren't
  linearizable.

## 5. The checker: tests/lib/linearize

The checker tests a key-value history for linearizability, key by key. It
is generic over a sequential model of one key's value (contracts.md), and
iocluster passes kv's own `apply` as that model. Real-time order: one
operation precedes another when it returned strictly before the other was
invoked. An operation with no response may take effect once, at any time
after its invocation, or never. An operation with an unknown result is
ordered, but its result isn't compared. The search is Wing and Gong's,
with Lowe's memoization of (operations taken, value).
`tests/unit/linearize.c` pins it with histories built by hand and by a
seeded generator.

## 6. Runs and records

- `make check` adds flag `256` to the all-flags profile, and runs one more
  profile with `256` and few other flags, a few short seeds each, within
  the program's minute on one core.
- The route bug (open/decide-route-compares-older-entry) is fixed first, by
  its own change. The clients family puts it back once and reports the
  first seed that finds it (I8, INVALID), trying at most 200 seeds. As built,
  no seed from 1 to 200 of profile 268 finds it;
  `tests/regression/matching_retry_after_eviction` scripts it.
- A failing seed the family meets on a product bug becomes an open record
  (docs/design/README.md "Open problems"). Nobody searches for more.

## Decisions

- Requests and reads form one family, under `256`, since reads go through
  the client library too. open/test-io-cluster-scheduler keeps membership
  changes (flag `32`). Flag `64` stays refused; the read barriers it was
  kept for now belong to the clients family.
- Rejected: reads under flag `64` as a family of their own. The reads need
  the programs, their `min_op` and the kv state, so two families would
  share the programs.
- Rejected: checking linearizability with the op positions that replies
  name, a polynomial check. It needs every abandoned request's position,
  taken from the history, which is not what clients observe. I9 does that
  white-box check and I10 the black-box one.
