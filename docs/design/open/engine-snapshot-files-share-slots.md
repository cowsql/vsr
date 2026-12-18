# Snapshot files share the others' file slots with links and streams

Kind: gap
Affects: `src/io/engine.c`, `src/io/snapshot.c`

Of the engine's `file_slots`, `2 * replicas` are the stores' own, for each
replica's directory and log (engine.md, "Engine file slots"). Every other
user takes from the rest, `file_slots - 2 * replicas`: the listeners, the
links, one per stream, and the snapshot module's files, kept (the base, the
latest capture, a pending base) and transient (a capture being written, a
fetch or base load, a file opened for its SYNC).

`vsr_io_layout`'s minimum, `2 * replicas + listen_count + links + streams`,
gives the rest one slot per listener, link and stream, and none to the
snapshot module. At the minimum, what the snapshot module holds therefore
comes out of the links' and the streams' shares:

- **A link taking over a socket** finds no slot, closes with `-ENFILE`, and
  its node redials after its backoff.
- **A served stream** is refused with `RETRY`.
- **A snapshot step** that finds none waits: CAPTURE and FETCH return
  `RETRY` to the core, a base load returns `RETRY` to its caller, and a file
  operation of an accepted job retries a millisecond later (snapshot.md,
  "Waits and deadlines"). A store's recovery reading a clients file waits
  as for any shortage of its open.

Kept files stay open as long as the replica needs them, so nothing bounds
how long such a wait lasts.

To close it: raise the minimum by the most the snapshot module of each
replica can hold at once, so that every user has its own share. The stores'
part was the choice made instead, since an attaching store was the one that
could wait without end.
