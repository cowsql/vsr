# A zero-copy send completes twice only once the executor accepted it

Governs: `src/io/uring.c`, `src/io/uring.h`, `src/sim/exec.c`, `src/sim/net.c`, `src/io/link.c`, `tests/lib/faulty_executor.c`, `tests/unit/link.c`, `tests/unit/sim_world.c`, `tests/unit/stream.c`
Formerly: 62

On both executors, completions are counted by these rules:

- A zero-copy send completes twice, its result and then its `NOTIF`, only
  once the executor accepted it. The result completion carries `MORE` and
  always precedes the `NOTIF`.
- A record rejected at translation completes exactly once, with the error
  and `MORE` clear. Translation rejects, among other shapes, `SKIP_SUCCESS`
  on a zero-copy or multishot record, an unknown flag, and an unsupported
  opcode. A first
  completion without `MORE` therefore means no `NOTIF` follows, and the
  slot is freed.
- A zero-copy send's `FIXED_BUFFER` range is not checked at translation.
  The kernel checks it, so an address outside the region completes
  `-EFAULT` with `MORE`, then its `NOTIF`. The simulation does the same.
- In a `LINK` chain, `SKIP_SUCCESS` records count zero completions, and
  after a failure the `-ECANCELED` completions arrive for slots already
  freed.

Why: io_uring posts one CQE for a request refused before its notification
exists, and has ordered the `NOTIF` after the result since 6.1. A counting
slot table works only under these rules.

Rejected:

- Synthesizing a `NOTIF` for rejected records: the kernel posts none, so
  the ring executor would have to invent completions.
- Counting one completion per zero-copy send: a slot would be freed while
  its `NOTIF` was still due.
