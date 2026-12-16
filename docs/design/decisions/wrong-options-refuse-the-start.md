# A log written under other options refuses the start and is left alone

Governs: `src/io/store.c`, `src/io/store.h`, `src/io/snapshot.c`, `src/io/codec.c`, `include/vsr-io.h`, `include/vsr.h`, `src/core.c`, `tests/unit/store.c`

An open ends the RECOVERY load with `VSR_IO_REFUSED` when content whose
checksum is good says that the log was written under other options: another
format, identity or geometry, or more than a configured limit allows. The
same status answers NEW and JOIN over a store that ran. The core latches
`VSR_FAILURE_IDENTITY`, and `vsr_io_store_status.refused` names the option.
docs/design/io/store-open.md "Refusals" lists the cases.

- It holds in every start mode, and it comes before damage as far as the
  open has read: a log that is both is refused, unless the damage ended the
  scan before the content that refuses.
- The store writes, renames and unlinks nothing before it refuses.
- The limits are judged by what the log holds, not by the options of the
  run that wrote it. A smaller limit is accepted when the log fits it after
  every record that the scan replays.
- The superblock's 104 bytes keep their place in every later format, and so
  do its magic, its format and its CRC.

Why:

- Damage sets the log aside and recovers from the peers
  (decisions/damage-is-a-lost-disk). A mistyped option would do that to every
  replica in turn, and a group that loses all its logs at once loses its
  data.
- The old option still opens the log, so the operator has only to put it
  back.
- A checksum tells the two apart: a bit that flipped breaks it, and an
  option that changed doesn't.

Rejected:

- `CORRUPT` for a geometry that differs: the operator reads damage where an
  option is wrong.
- The limits in the superblock, and a refusal when one is smaller: a limit
  could never be lowered again, though the log fits it.
- A failure code of its own in the core: `IDENTITY` already means that the
  store isn't the one these options name, and the store's status has the
  rest.
- Scanning on behind an unreadable range for content that refuses: the log is
  damaged under any options, and the old ones would set it aside as well.
- Judging a clients record above `result_bytes` by its length alone: one
  flipped bit in the length would refuse every later start.
