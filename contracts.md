# Contracts of goal 442 (engine-shortage)

Binding while the goal runs; the design is `engine-shortage.md`. Names here
are the ones the changes share. Each change keeps them exactly.

## src/io/errors.h (made by "Errno classes and status")

Header only, covered by `docs/design/io/engine.md`.

```c
enum vsr_io_errno_class {
    VSR_IO_ERRNO_SHORTAGE,    /* retried after the engine's backoff */
    VSR_IO_ERRNO_ENVIRONMENT, /* retried, shown in vsr_io_stats.waiting */
    VSR_IO_ERRNO_PROGRAMMING  /* stops the engine */
};

/* result: a negative errno. The lists of engine-shortage.md section 1;
 * an errno in no list is ENVIRONMENT. */
static inline enum vsr_io_errno_class vsr_io_errno_class(int32_t result);
```

## Engine (made by "Errno classes and status")

- `uint64_t vsr_io_engine_backoff(const struct vsr_io *io, uint32_t attempts)`
  in `src/io/engine.h`: `connect_backoff_ns << min(attempts - 1, 4)` for
  `attempts >= 1`, saturating below `VSR_NO_DEADLINE`.
- `int32_t vsr_io_engine_waiting(const struct vsr_io *io)` in
  `src/io/engine.h`: what `vsr_io_get_stats` puts in `waiting`. The first
  nonzero of: `io->links.listener_table[i].waiting` for `i` from 0 to
  `listen_count - 1`, `io->clears_waiting`, `io->submit_waiting`.
- Fields, zero until a later change sets them (positive errnos):
  - `int32_t waiting` in `struct vsr_io_listener` (`src/io/link.h`), set by
    "Retry listeners, one ACCEPT";
  - `int32_t clears_waiting` in `struct vsr_io` (`src/io/engine.h`), set by
    "Set aside store slots";
  - `int32_t submit_waiting` in `struct vsr_io`, set by "Offer refused records
    again".
- Deadline kinds, after `VSR_IO_DEADLINE_CAPTURE` and before
  `VSR_IO_DEADLINE_KINDS`, in this order:
  - `VSR_IO_DEADLINE_LISTEN`, index = listener, `listen_count` handles;
    popped ones go to `vsr_io_links_deadline(io, kind, index, now)`;
  - `VSR_IO_DEADLINE_CLEAR`, index 0, one handle; popped, it goes to
    `void vsr_io_engine_clears_deadline(struct vsr_io *io)` in
    `src/io/engine.h`.
  Until the changes that use them land, nothing arms them, and both handlers
  ignore them.

## Public (include/vsr-io.h)

- `struct vsr_io_stats`: `int32_t waiting;` takes the place of `uint32_t
  reserved;` after `failure` ("Errno classes and status").
- `struct vsr_io_executor_ops`:
  ```c
  int (*submit_and_wait)(void *ctx, const struct vsr_io_sqe *sqes,
                         uint32_t count, uint32_t *taken, uint32_t want,
                         uint64_t min_wait_ns, uint64_t deadline_ns);
  ```
  `taken` may be NULL ("Report the records taken").
- `struct vsr_io_hooks`, at its end:
  ```c
  void (*refused)(void *ctx, const struct vsr_io_event *event, int status);
  ```
  ("Offer refused records again").
- `struct vsr_io_options`: `uint64_t dial_timeout_ns;` right after
  `handshake_timeout_ns` ("Dial timeout, no-entry RETRY").

## Engine file slots (made by "Set aside store slots")

- `uint32_t vsr_io_engine_slot_alloc(struct vsr_io *io)` keeps its name and
  serves every user but the stores' directory and log.
- `uint32_t vsr_io_engine_store_slot_alloc(struct vsr_io *io)`: a slot for a
  store's directory or log, from the set-aside part. Freeing and clearing say
  which part the slot goes back to; the change chooses how (a flag argument,
  or a record the engine keeps per slot).
