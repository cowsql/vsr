# A FILES_UPDATE whose offset plus length wraps passes the table check

Kind: bug
Affects: `src/io/uring.c`

`vsr_io_uring_translate` checks a `FILES_UPDATE` record against the
registered file table with `record->offset + (uint64_t)record->length >
uring->files_registered`, so that a slot beyond the table completes
`-EINVAL`, as the executor contract in `docs/design/io/uring.md` says. The
sum is computed in 64 bits and is not checked for overflow. An `offset`
above `UINT64_MAX - length`, such as `UINT64_MAX` with `length` 1, wraps to
a small value and passes. The record then reaches the kernel with that
offset in `sqe->off`, and the kernel's answer replaces the contract's
`-EINVAL`.

The engine never builds such a record: its offsets are slots it owns. A
caller's own record could.

Refusing an `offset` that is not below `files_registered`, before the sum,
would close it. A unit row in `tests/unit/uring_translate.c` with `offset`
`UINT64_MAX` and `length` 1 would pin it.
