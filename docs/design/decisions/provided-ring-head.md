# Query the provided-buffer ring head when cached room runs out

Governs: `src/io/uring.c`

When a `PROVIDE` would exceed the capacity visible from the cached head,
ask the kernel for the current head with `IORING_REGISTER_PBUF_STATUS`.
Use the ordinary ring fd for an application-owned ring. Report a query
error as its negative errno; report `-ENOSPC` if there is still too
little room. The thread that prepares, submits and registers makes this
register call. It waits for neither disk nor network. Since only a query
advances the cached head, expect one about once per ring's worth of buffers
provided in normal operation, not just when a ring is actually full.

Why: the kernel may have consumed buffers since the last provision. Both
public prep and the owning executor can use that space without overwriting
live entries or making the caller track the same ring a second time.

Rejected: requiring the caller to guarantee space would remove a register
call from prep but would also remove the checked capacity contract. Asking
on every provision is unnecessary while cached room suffices.
