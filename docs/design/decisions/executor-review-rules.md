# Direct opens strip O_CLOEXEC, multishot ends on a full queue, and want is bounded

Governs: `src/io/uring.c`, `src/io/uring.h`, `tests/lib/uring_executor.c`, `src/io/link.c`, `src/io/engine.c`
Formerly: 68

- A `DIRECT` `OPENAT` strips `O_CLOEXEC`: the kernel refuses it on a slot,
  as it refuses `SOCK_CLOEXEC` on a direct accept.
- On the ring, a multishot receive or accept can also terminate with a
  positive result and `MORE` clear, when the completion queue is full at a
  delivery. So `cq_entries` must exceed the completions pending records can
  post (the test driver refuses `cq_entries` below 2 * `sq_entries`),
  and a caller re-arms on any completion with `MORE` clear.
- On the ring, `submit_and_wait` refuses a `want` above the completion
  queue's size with `-EINVAL`. The simulation's completion queue has no
  size.

Why: the kernel does not overflow multishot completions, it ends the
request. Refusing an unsatisfiable `want` beats waiting until the deadline.

Rejected:

- Silently clamping `want`: the caller would wait for less than it asked.
- Queuing multishot CQEs in the overflow list: the kernel does not, so the
  executor would differ from it.
