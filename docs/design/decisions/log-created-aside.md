# The log is created as `log.tmp` and takes its name once it is whole

Governs: `src/io/store.c`, `src/io/store.h`, `tests/unit/store.c`

A missing log is created under the name `log.tmp`: preallocated, its
superblocks and first segment header written, then flushed with an `FSYNC`
in both sync modes. Only then is it renamed to `log`. A directory therefore
holds no `log`, or a whole one.

- `log.tmp` is opened with `O_CREAT | O_TRUNC`, so one that an earlier
  crash left is replaced. No open reads it.
- The flush is a full `FSYNC`, without `DATASYNC`, in DSYNC mode too. It
  covers the file's size, which the FALLOCATEs set and recovery checks
  against the superblock.
- Every open fsyncs the directory before the store is `READY`, whether it
  created the log or recovered it. A store that is `READY` has its log's
  name on media.
- The store owns the directory's file slot. It opens the directory before
  it looks for the log and keeps it open until the detach. The snapshot
  module fsyncs a clients file's name through the same slot.

Why:

- A crash during a creation in place left a `log` without valid
  superblocks, which recovery calls `CORRUPT` under every start mode,
  though nothing had been acknowledged.
- A `log` whose name never reached the media goes with every SYNC that
  completed `OK`.
- A process that dies between the rename and the directory's fsync leaves a
  name that only the page cache holds. The next open finds the log and
  would acknowledge SYNCs over it, so it fsyncs the directory as well.
- One slot for the directory is enough, and the store needs it first. A
  snapshot step never has to open the directory, so it can't fail to.

Rejected:

- Creating in place and taking a log without a valid superblock for a
  missing one: it hides a lost superblock of a written log
  (decisions/recover-missing-log).
- Unlinking a leftover and creating with `O_EXCL`: one more record for the
  same result.
- Fsyncing the directory only after a creation: the name that a dead
  process left would stay in the page cache.
- The snapshot module owning the fsync: the store would wait for a module
  that is built on it.
- A second slot of the store's own for the directory: an engine at its
  minimum has two slots for each replica.
