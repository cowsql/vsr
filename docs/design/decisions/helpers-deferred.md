# No public helper beyond the slab loan until a need appears

Governs: `include/vsr-io.h`, `src/io/crc32c.h`, `src/io/pool.c`
Formerly: io-design 14

The library offers the application no helper that the I/O contract does not
need. The one public helper is the slab loan of the registered pool:
`vsr_io_slab_acquire` lends the caller a slab for its own request bodies and
file I/O, which the engine then sends and writes with fixed-buffer
operations, and `vsr_io_slab_release` returns it once nothing of the
caller's covers it (decisions/send-memory-and-lent-slabs). The others stay
internal:

- CRC32C exists once, in `src/io/crc32c.h`, shared by the I/O layer and the
  client bookkeeping (decisions/client-open-and-counter), and is not public.
- The atomic-publish sequence (write a temporary file, fsync, rename, fsync
  the directory) is what the fetch of a clients file does, and is not public.

Either becomes public when an application asks for it.

Why: no demonstrated need yet. The slab loan has one: the first
application's request bodies are its own database pages, so lending pool
slabs is the difference between registered and unregistered zero copy on the
primary's hottest send.

Rejected: public CRC32C and atomic-publish helpers now: no application has
asked for them, and a public helper is a contract to keep.
