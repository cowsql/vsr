# Under SQPOLL, deinit's drain does not wait for unconsumed SQEs

Kind: gap
Affects: `src/io/uring.c`

`drain` in `src/io/uring.c` cancels every request in flight with
`IORING_REGISTER_SYNC_CANCEL` before the ring closes. Under SQPOLL, an SQE
that the SQ thread has not consumed yet is not a request yet. The cancel
does not see it, and the kernel's asynchronous teardown cancels it instead.
A request that started there could complete into caller memory after
deinit returns.

This has not been reproduced. Submitting receives and calling deinit at
once, with the SQ thread asleep, gave none in 5000 receives. Having the
drain first wait for the SQ thread to consume every published SQE (the SQ
head reaching the tail) would close it.
