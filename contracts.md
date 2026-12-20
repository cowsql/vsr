# kv's private interfaces

## Ring and server

`kv-ring.h` exposes records and the registrar, not Linux entries. No public library header changes. These are kv-private:

```c
struct kv_ring;
int kv_ring_open(struct kv_ring **out, uint32_t file_slots,
                 uint32_t buffer_regions, bool *no_ring);
struct vsr_io_executor kv_ring_registrar(struct kv_ring *ring);
uint32_t kv_ring_room(const struct kv_ring *ring);
void kv_ring_publish(struct kv_ring *ring, const struct vsr_io_sqe *records,
                     uint32_t count);
uint32_t kv_ring_reap(struct kv_ring *ring, struct vsr_io_cqe *out,
                      uint32_t capacity);
int kv_ring_enter(struct kv_ring *ring, uint64_t deadline_ns);
int kv_ring_cancel(struct kv_ring *ring);
void kv_ring_close(struct kv_ring *ring);
```

Open requests kv's existing queue sizes, registers both sparse tables, and owns the translator's allocation. Failure unwinds partial acquisition, sets `*out = NULL`, and returns negative errno. Only setup's ENOSYS or EPERM sets `*no_ring`. `publish` assumes `count <= room`, fills the final mapped slots in order and publishes the batch together. `enter` submits the whole outstanding SQ, not the last publish count. A return to the loop on a short enter must not wait for an unsubmitted entry. Retry unconsumed entries in place without preparing more work. If the short enter cut a linked chain, return `-EIO` and stop: the suffix cannot be submitted on its own. Otherwise zero is progress, expiry, or a retry; negative errno is fatal. Deadline is absolute monotonic ns, including `VSR_NO_DEADLINE`; due now means do not sleep. `reap` returns translated records. Do not ignore a successful client accept raced by shutdown.

Normal shutdown: stop producing app work, drive engine through STOP, detach and close until stats.closed, an empty prepare and a consumed SQ agree (listeners must be free and no orphaned accepted descriptor may remain), synchronously cancel outstanding requests and reap their final completions. Retain the single-shot app record count or equivalent ownership state until all have been collected. `cancel` is used with the SQ consumed; if pending SQ entries remain, submission/draining must be coordinated first. It returns 0 or a negative errno and does not discard completions. `close` is only for a quiescent ring; it releases resources, it is not cancellation. Finish registrar calls before destroying the ring. Startup fails before any records are prepared. On a fatal run error with possible engine I/O, don't infer safety from a CQE count (skip-success, multishot and zero-copy), or from close. If quiescence cannot be proved, report the error and terminate the process without freeing potentially live storage.

## Iteration

`kv-server.c` owns a single iteration, private signature: input is server state, a monotonic timestamp, translated CQEs and available SQ capacity; output is kv/engine records and the next absolute deadline. It dispatches completions by owner. It runs the four nonblocking primitives, consumes forwarded ops before invalidation, offers COMPLETEs and STOP before requests including retained ones, and retains untaken events or releases permanently refused loans. Preserve the existing request bound. If a batch won't fit, do not call prepare; return control to the ring for progress. No I/O through logging, fd disposal, clock sampling, registration (detach), or translation inside the iteration. The outer loop performs effects and teardown. No change to public types, wire frames, persistent format, routing, durability, limits, or lone-client timing policy.

## Client connections

`kv_connections_complete`, `kv_connections_ready`, and `kv_connections_prepare` do no synchronous I/O. Use tracked single-shot CLOSE records for ordinary client hangup or hold descriptors for disposal by the outer loop; a connection is not reusable until its old fd is accounted for. If close or logging is deferred, expose a kv-private `void kv_connections_flush(struct kv_connections *c)` called outside the iteration and before waiting (including during shutdown); it may be a no-op if no effects remain. Lifecycle-only open and close still live outside the iteration. Keep the existing diagnostic on accept failure and the retry deadline. The server must also process connection CQEs racing cancellation, not forget accepted fds. In particular, a successful ACCEPT may first be reaped by the cancellation drain itself. The drain must dispatch it before releasing connection storage; counting it without dispatch loses the fd. Check this case by delivering an ACCEPT success in the drain and checking that the fd is closed at teardown, without depending on loopback timing. No change to protocol or client-visible semantics.
