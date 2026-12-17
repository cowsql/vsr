# vsr_io_run drops a STREAM_OPEN that the engine refuses with ELIMIT

Kind: gap
Affects: `src/io/loop.c`, `include/vsr-io.h`

`vsr_io_run`'s `run_submit` drops every event `vsr_io_submit` refuses
with anything but `AGAIN`, that is `EINVAL` or `ELIMIT`, and only counts
it in `events_rejected` (decisions/ready-made-loop). Its hooks have no
channel for a status. One `ELIMIT` refusal needs one: a STREAM_OPEN while no
stream or no link is free (`vsr_io_streams_open`). The stream is never opened,
so the requester never gets the STREAM_END for its cookie and cannot learn to
retry.

A caller that must see this refusal runs its own loop today. A status
channel in `struct vsr_io_hooks` would close this: a hook that receives
each refused event and its status.
