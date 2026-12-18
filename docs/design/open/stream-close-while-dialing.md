# A close that finds a requester's stream still dialing never finishes

Kind: bug
Affects: `src/io/stream.c`, `src/io/engine.c`

Met while writing `test_run_refused_hook` in `tests/unit/engine.c`. An
engine with no replica runs `vsr_io_run`. Its step hook submits one
STREAM_OPEN to a node whose address is set but that runs no engine. On its
next call, before the link has dialed, the hook calls `vsr_io_close`. The
close's `vsr_io_streams_shutdown` leaves the stream ENDING. After that the
poll forwards no op, the engine holds no slot, and `vsr_io_prepare` reports
no deadline, so the loop blocks in `submit_and_wait` for ever. The engine
stays CLOSING with one active stream. The test avoids it: it closes only
after the stream's STREAM_END.

Why the ENDING stream waits is not yet known: no deadline or record of its
own wakes the engine for it. A fix would end such a stream at once, or give
the engine a deadline that ends it.
