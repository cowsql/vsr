# An optimized GCC build fails with warnings as errors

Kind: gap
Affects: `src/io/stream.c`, `src/io/link.c`, `src/io/snapshot.c`, `src/io/store.c`, `src/io/engine.c`, `src/io/replica.c`

With `CC=gcc CFLAGS='-O2 -g -DNDEBUG'` and `configure --enable-werror`, GCC
16.2 fails to build the library:

| Where | Warning |
| --- | --- |
| `source_chunk` in `src/io/stream.c` | `-Wanalyzer-null-dereference` |
| `link_close` in `src/io/link.c` | `-Wanalyzer-null-dereference` |
| `load_done` in `src/io/snapshot.c` | `-Wstrict-aliasing` |
| a memset in `src/io/store.c`, inlined into `index_apply` | `-Warray-bounds` |
| a memset in `vsr_io_store_base_record` | `-Warray-bounds` |
| `place` in `src/io/engine.c` and in `src/io/replica.c` | `-Wanalyzer-deref-before-check` |

CI builds with Clang only, so nothing catches these. The build stops at the
library, so warnings in code built after it are not known.

To close it: change the code, or the flags `configure.ac` enables for GCC,
until that build passes, and add a GCC build to CI.
