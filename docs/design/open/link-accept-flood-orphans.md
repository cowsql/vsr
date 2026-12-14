# An accept flood past the orphan table leaks descriptors

Kind: bug
Affects: `src/io/link.c`, `src/io/link.h`

The engine may be closing or have no free link entry. In that case
`listener_accepted` parks the accepted descriptor in `links.orphans`
(`VSR_IO_LINK_ORPHANS`, 16 entries) until a CLOSE goes out at prepare. A
multishot ACCEPT can post a whole completion batch of accepts between two
prepares. The 17th and later descriptors are then forgotten and stay open
for the life of the process. Repeated connection floods against a full link
table can exhaust the process's descriptors.

The module is sans-IO, so it cannot just call close(2) itself. Two fixes
would close it:

- stop re-arming the multishot ACCEPT while no link entry is free, so the
  kernel's backlog bounds the rest, and re-arm it when a link frees;
- size the orphan table to the engine's completion batch.

Either needs a decision. The unit harness cannot reproduce the flood: its
listener backlog and socket table are smaller than the table.
