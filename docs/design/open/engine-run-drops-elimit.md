# vsr_io_run drops the events the engine refuses with ELIMIT

Kind: gap
Affects: `src/io/loop.c`, `include/vsr-io.h`

`vsr_io_submit` leaves a REQUEST unconsumed with `ELIMIT` when it comes from
a client incarnation the store does not know and the client table is full.
The caller is then meant to answer `LIMIT` to the client. `vsr_io_run`'s
`run_submit` drops every event refused with `EINVAL` or `ELIMIT`, and only
counts it (decisions/ready-made-loop). Its hooks have no channel for a
status, so a caller of the ready-made loop cannot answer `LIMIT`. The client
sees no reply and times out.

A caller that must answer `LIMIT` runs its own loop today. A status channel
in `struct vsr_io_hooks` would close this: a hook that receives each refused
event and its status.
