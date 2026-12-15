# A mid-batch flush that the kernel answers -EAGAIN or -EBUSY is fatal

Kind: question
Affects: `src/io/uring.c`

`submit_and_wait` treats `-EAGAIN` and `-EBUSY` from `io_uring_enter` as
transient in two places: the enter after the whole batch is placed, and
each wait. It returns 0 there and expects the caller to reap first.

When a batch outgrows the free SQ, `ensure_space` flushes it mid-batch
with an enter. That path returns every negative errno as it comes, so
`submit_and_wait` makes it the executor's sticky failure. A flush that
leaves the SQ short of room on a ring without `SQPOLL` is `-EBUSY` and
fatal too, and under `SQPOLL` the `IORING_ENTER_SQ_WAIT` enter is fatal on
anything but `-EINTR`. The same kernel answer is thus transient at the end
of a batch and fatal in its middle.

A mid-batch failure has records already placed in the SQ, and the
contract has no way to say which records a failed call took
(open/engine-submit-failure), so failing may be the only sound answer.
Nothing has reproduced such a failure.

Closing it takes a choice: keep these failures fatal and say so in the
contract, or reap or retry inside `ensure_space` (completions can be
copied out only through `reap`, so a retry would wait or loop).
