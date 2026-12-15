# Some conformance rows skip over the ring

Kind: gap
Affects: `tests/integration/executor_conformance.c`

On the uring columns of `tests/integration/executor_conformance`, four rows
can skip, and a skipped row's answers are checked only against the
simulation.

Two skip on every runner:

- `fallocate_enospc` needs a bounded disk. The ring factory sets
  `disk_capacity = 0`.
- `connect_unreachable` needs partition control. `ring_partition` returns
  `-ENOTSUP`.

Two skip depending on the runner and the build tree:

- `odirect_alignment` and `odirect_address` skip when the directory's
  filesystem refuses `O_DIRECT` or serves misaligned direct I/O buffered
  (the test probes with a misaligned `pread`).
- `odirect_address` also skips when the file's direct-I/O memory alignment,
  as `statx` reports it (`STATX_DIOALIGN`), is 0 or above 512.

The factory could run inside a mount namespace (`unshare -rm`) with a
size-limited tmpfs, which would bound the disk. It could also cut the
network with a namespace or a firewall rule. A CI runner whose build
directory is on a filesystem that rejects misaligned direct I/O, with a
memory alignment of at most 512, would run the `odirect_*` rows. Any of
these would close the matching rows.
