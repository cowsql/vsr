# The file-slot minimum is below what a replica holds

Kind: bug
Affects: `src/io/engine.c`, `src/io/store.c`

`vsr_io_layout` asks for two file slots per replica, beside one per
listener, link and stream. A replica's snapshot module can hold more at
once: the kept clients files and several transient ones (the `file_slots`
comment in `include/vsr-io.h`), beside the store's directory and log, which
fill the two. The slots are one pool for the whole engine
(`vsr_io_engine_slot_alloc`), so what one replica holds above its two
comes out of the shares of the others, the links and the streams.

What runs out decides what happens:

- **A store opening its directory or its log**, or its recovery reading
  the clients file, waits (decisions/an-open-waits-for-resources), and its
  status says `ENFILE`. It happens when replicas share an engine: one is
  attached, or attached again, while the others' files and the listeners,
  links and streams hold every slot. Nothing bounds how long that lasts.
- **A snapshot step** waits. CAPTURE and FETCH return `RETRY` to the
  core, and a base load returns `RETRY` to its caller. A file operation
  of an accepted job retries a millisecond later. A served stream is refused with `RETRY`. Kept files stay open,
  so nothing bounds how long such a wait lasts.
- **A link taking over a socket** closes with `-ENFILE`.

No test attaches a replica with the slots used up.

To close it: make the minimum cover the most each replica can hold, or
set the log's slot aside for each replica so that snapshot files cannot
take it. Add a case with two replicas at the minimum, one holding its
snapshot files, in which the other opens its log.
