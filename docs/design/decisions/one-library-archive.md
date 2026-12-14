# One libvsr.a holds the core, the I/O layer, the simulation and the client

Governs: `include/vsr-io.h`, `Makefile.am`, `vsr.pc.in`
Formerly: io-design 32

One archive, `src/libvsr.a`, with one pkg-config file, `vsr.pc`, holds the
core, the I/O engine, the io_uring executor, the simulation and the client.
Their sources are under `src/io`, `src/sim` and `src/client`, beside the
core's in `src/`. `libvsr.a` depends on libc alone, since the executor
drives io_uring by raw syscalls over a vendored header
(decisions/io-uring-baseline).

The core's zero-dependency property is a property of its sources: a program
that uses only the core pulls in only the core's objects from the archive,
and `nm -u src/libvsr.a` shows what each object needs
(`docs/development.md`).

Why: one archive and one pkg-config file are simpler to ship and to test.

Rejected: a separate `libvsr-io.a`. A second archive and pkg-config file to
ship, when the linker already keeps a core-only program free of the I/O
objects.
