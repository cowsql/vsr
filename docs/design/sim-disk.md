# Simulated disks

Covers: `src/sim/disk.c`
Contract: `include/vsr-sim.h` (inspection and disk faults); `include/vsr-io.h` (disk records)
Tests: `tests/unit/sim_world.c`, `tests/integration/executor_conformance.c`

## Purpose

Each simulated node has its own files and directories. The disk applies
faults, models durability, and lets the harness inspect the result of a crash.

## Invariants

The disk follows [simulation](sim.md) invariants 1–4 (random draws, replay,
scheduling), 7 (durability), 8 (ownership) and 9 (lifetimes).

## How it works

### Files, directories and records

Each node's disk is a tree of directories and files under one root. A
file is an inode, which outlives its last name while a descriptor holds it
or a crash may still bring the name back, and an array of blocks of
`block_bytes`. A block records:

- its current bytes;
- its durable copy, which is what a crash keeps;
- the version of its last write, and the version its durable copy holds;
- whether it was written since its last covering sync, and the last version
  that a failed `FSYNC` lost.

A block never written reads as zeros, as does a hole. The disk's used
bytes count the allocated blocks of the files that have a name or an open
descriptor. A removal that a crash undoes counts its blocks again, past
`capacity_bytes` if need be.

The disk also keeps the name changes that a crash may still undo, oldest
first. `OPENAT`, `MKDIRAT`, `RENAMEAT` and `UNLINKAT` each add one when they
create, move or remove a name.

Paths resolve from the node root, or for a relative path from an open
directory descriptor. They allow `.` and `..`; `..` of the root is the
root. A component over 255 bytes is `-ENAMETOOLONG`, an empty path or a
missing directory on the way `-ENOENT`, and a file on the way
`-ENOTDIR`. A start descriptor that is not a directory is `-ENOTDIR`, a
removed one `-ENOENT`, and `FIXED_FILE` on a path record `-EINVAL`.

- `OPENAT` honours `O_CREAT`, `O_EXCL`, `O_TRUNC`, `O_DIRECTORY` and the
  access mode, and keeps the other flags for the data records. A new file
  takes the mode in the record's `length` (masked to `07777`). It opens a
  directory read-only (else `-EISDIR`), and `O_TRUNC` truncates only with
  write access. `O_CREAT` with `O_DIRECTORY` of a missing name is
  `-EINVAL`.
- `MKDIRAT` creates an empty directory with the mode in `length`; an
  existing name is `-EEXIST`.
- `RENAMEAT` takes no flags. It replaces a target of the same kind (a
  directory only when it is empty, else `-ENOTEMPTY`), and refuses to
  move a directory into its own subtree (`-EINVAL`). The root, `.` or
  `..` on either side is `-EBUSY`, and renaming a name onto itself does
  nothing.
- `UNLINKAT` removes a file, or an empty directory with `AT_REMOVEDIR`;
  the wrong kind is `-EISDIR` or `-ENOTDIR`, and another flag `-EINVAL`. A
  removed directory that is still open stays until its last descriptor
  closes.
- `STATX` reports the type, mode, size (0 for a directory) and
  `stx_blksize`, which is the block size. With `AT_EMPTY_PATH` and an
  empty path it reports the descriptor itself. A null result buffer is
  `-EFAULT`.
- `GETDENTS` lists a directory's names as they are when its latency
  elapses, without `.` and `..`
  ([decisions/directory-listing](decisions/directory-listing.md)). A null
  buffer is `-EFAULT`.

A data record applies its effect when its latency elapses. The latency is
drawn from `[latency_min_ns, latency_max_ns]`, or from the fsync range for
`FSYNC`, so two records on one file may complete in either order. Path
records wait the same latency, and of the faults meet only `error_ppm`.

- **Checks at start.** A read on a write-only description, or a write on a
  read-only one, is `-EBADF`. A data record on a directory is `-EISDIR`
  and on a socket `-EINVAL`. A null buffer, or a `FIXED_BUFFER` one
  outside its region, is `-EFAULT`; more than `INT32_MAX` bytes is
  `-EINVAL`. With `O_DIRECT`, the offset and every length must be
  multiples of the block size, else `-EINVAL`. The address is not
  checked, as the kernel bounces it
  ([decisions/executor-conformance-cases](decisions/executor-conformance-cases.md)).
  `FSYNC` takes only `DATASYNC`, and is `-EINVAL` on a socket.
  `FALLOCATE` of 0 bytes or with a mode is `-EINVAL`.
- **Errors.** With `error_ppm`, drawn when the record completes, one of a
  kind in `error_ops` completes `-EIO`, and changes nothing unless it is the
  `FSYNC` of a file. 0 there stands for every kind but the path records. A
  kind left out draws nothing.
- **Hangs.** While `vsr_sim_disk_hang` holds a node's disk, the latency event
  of each record waits on the node once it reaches the top of the queue. The
  end of the hang puts them back with their due times and sequences, so those
  already due complete at the current clock, in their order. Starts, and so
  refusals, go on. `vsr_sim_disk_hang_ops` hangs only the kinds in its set,
  as `error_ops` names them; `vsr_sim_disk_hang` is it with every kind or
  none. A new set puts back the waiting events whose kind left it, as the end
  of a hang does, and keeps the others waiting.
- **Reads.** A read returns the bytes at completion time, short at the end
  of the file. With `bitrot_ppm`, per block read, one byte of the returned
  copy changes, and the result reports no error.
- **Writes.** A write or `FALLOCATE` that needs new blocks past
  `capacity_bytes`, or that `enospc_ppm` picks, is `-ENOSPC` and changes
  nothing. A write marks its blocks written; with `O_DSYNC` or `O_SYNC`
  they become durable at once. `FALLOCATE` allocates zeroed blocks, which
  are not marked written, and extends the size.
- **Sync.** `FSYNC`, with or without `DATASYNC`, copies the file's
  unsynced blocks when it starts. It makes each copy durable when it
  completes, unless the block's durable copy is already newer or the file
  was truncated since. A write that completes after the `FSYNC` started is
  not covered, even one submitted before it: only a `LINK` orders them.
  `FSYNC` of a directory makes durable, when it completes, the name
  changes in it that had completed when it started.
- **Failed sync.** An `FSYNC` of a file that fails loses the versions it
  copied, but for those durable by then: reads still return them, and no
  `FSYNC` makes them durable. A later write gives the block a new version,
  which is not lost. One of a directory that fails changes nothing.
- **Crash, names.** Each name change at risk, oldest first, is kept with
  `unsynced_keep_ppm` and becomes durable, or is undone. One that builds on
  an undone change is undone without a draw
  ([decisions/sim-crash-loses-names](decisions/sim-crash-loses-names.md)
  says which do).
- **Crash, blocks.** Then each block written since its last covering sync
  survives with `unsynced_keep_ppm`, and becomes durable; otherwise, and
  always without a draw when its last version is lost, it reverts to its
  durable copy, or to zeros. The size is not rolled back, so
  a torn append leaves zeros inside the file. A record whose latency had
  not elapsed never reached the disk, and is lost whole. Inodes and
  directories with no name left are freed.

### Inspection

The inspection functions read a node's disk by path from its root, with no
faults and no time, whether the node is up or crashed:

- `vsr_sim_file_read` returns what a read would return now, unsynced
  writes included.
- `vsr_sim_file_read_durable` returns each block's durable copy, and zeros
  where there is none, up to the current size. It says nothing of whether
  the file's name is durable.
- `vsr_sim_file_corrupt` inverts bytes in place, up to the file's size; a
  range past it changes nothing. In a clean block the change is durable;
  in a written block it is subject to the crash model, like the write. A
  hole it touches gets a block, which counts as used bytes without the
  capacity check.
- Directory listings are in `strcmp` order of the names. An entry reports
  a file's size, and 0 for a directory.

They draw nothing from the generator.

## Edges

The [simulation](sim.md) owns node lifecycles, descriptors, and operation
scheduling. Its crash sequence applies the disk model after dropping
executor state.

## Failure handling

File records report negative errnos as above. The
[simulation's error rules](sim.md#failure-handling) apply to the inspection
functions and to assertion or allocation failures.

## Tests

`tests/unit/sim_world.c` checks failures, hangs, inspection and replay of
the crash model. `tests/integration/executor_conformance.c` checks the same
record contract on simulated disks and on real filesystems.

## Known limits

The disk and the Linux test driver differ on cancellation, direct I/O
alignment and other unspecified behavior (open/sim-kernel-divergence).
