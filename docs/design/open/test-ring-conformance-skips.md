# Four conformance rows always skip over the ring

Kind: gap
Affects: `tests/integration/executor_conformance.c`

On the uring columns of `tests/integration/executor_conformance`, four rows
skip, so those answers are checked only against the simulation:

- `odirect_alignment` and `odirect_address` need a build tree on ext4 or
  XFS. btrfs and tmpfs serve misaligned direct I/O buffered.
- `fallocate_enospc` needs a bounded disk. The ring factory sets
  `disk_capacity = 0`.
- `connect_unreachable` needs partition control. `ring_partition` returns
  `-ENOTSUP`.

The factory could run inside a mount namespace (`unshare -rm`) with a
size-limited tmpfs, which would bound the disk. It could also cut the
network with a namespace or a firewall rule. A CI runner with an ext4 or
XFS build directory would run the `odirect_*` rows. Any of these would
close the matching rows.
