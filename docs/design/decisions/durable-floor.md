# The durable floor is exact: every record carries the acknowledged sequence

Governs: `src/io/store.c`, `src/io/store.h`, `src/io/codec.h`, `src/io/wire.h`, `include/vsr-io.h`, `tests/unit/store.c`
Formerly: 50, 88, 114, 124

Every record carries `flushed`, the store's `durable` when it was packed.
The superblocks and segment headers carry a `durable_floor` as well
(decisions/log-format). In durable mode `durable` is the largest sequence a
SYNC acknowledged to the core (or the sequence found at recovery). In
replicated mode it follows the sequence on media, whether or not a core SYNC
is pending: what flushes covered, or what was written in DSYNC mode.

Recovery's floor F is the maximum over the superblock it chose, every
valid segment header and the `flushed` of every CRC-valid record of the
generation anywhere in the file, not only of the replayed chain. Where the chain
ends in a slot, the rest of the slot is swept, and once the chain is over,
every slot it never visited; a swept range is tried at every aligned
position, so a record behind a torn one counts. A record longer than the
configured limits counts by its header alone, whose CRC covers `flushed`.

Recovery takes the log for damaged (decisions/damage-is-a-lost-disk) when:

- a range of the file cannot be read, wherever it lies: it can hide a floor
  above every one found;
- the last sequence the chain replays is below F, so the first record it
  lacks is at or below F (a bad range is read once more before it is
  judged; decisions/recovery-successor-rule says where the chain ends);
- a valid record the chain replays has content that contradicts the log
  (`index_apply`), above F as below it; a record the sweep finds only
  raises F, and its content is not checked;
- the recovered log has an op of `[log_begin, log_end)` that its scan did
  not replay.

A bad record above F is the expected torn tail.

The floor reaches media without waiting for the next record: when
`durable` rises above the floor of the newest superblock and no record was
packed since, an interval of `flush_interval_ns` (100 ms when zero) starts,
in both durability modes. A later rise does not restart it. If no record was
packed since the last rise when it ends, an idle superblock write persists
the new floor. Under a steady load whose records are on media before the
next one is packed, that can be one superblock write per interval.

In FDATASYNC mode the store flushes on its own behalf after any completed
superblock write that raised the floor on record (the idle write, or a
growth or freeing write carrying a higher `durable_floor`), through the same
request a freed slot's superblock uses (decisions/freeing-floor); an O_DSYNC
write needs no flush.

The residual: media corruption of the last flushed records, before a
later record or the idle write's flush puts their floor on media, reads as
a torn tail, and the transactions it takes are lost. Freeing keeps every
revision from the sequence on media on (decisions/freeing-floor), so a
legitimate recovery replays every op of its log, and this residual is not
widened by freeing. It can bring back an older row only through slots
freed for newer revisions, and then the op check above refuses a row with
holes in its log. Its client table has no such cheap check: a missing
CLIENTS record leaves an older one, which the core repairs by replay
(decisions/older-row-client-table).

Why:

- In DURABLE mode a replica that silently drops an acknowledged
  transaction can vote twice after a restart.
- In replicated mode a floor that never rose made any damaged record a torn
  tail. A start then reused the damaged log and unlinked its checkpoint's
  clients file as a stray, though for a group of one they can be the only
  copy (decisions/damage-is-a-lost-disk).
- A floor only as fresh as the last superblock would misread corrupted
  durable records as a torn tail. A record's `flushed` is an
  acknowledgement whenever it was written, so a floor that stopped at the
  bad record would never see the floor a later durable record carries.
- Flushed blocks survive a crash, so only media corruption reaches the
  residual.
- An older row's ops lay in slots freed for newer revisions: serving it
  would hand the core a log with holes.
- Without its own flush, the idle write sat in the page cache until the
  next SYNC's flush, which comes only with the next record, so the window
  the idle write closes stayed open exactly when the log was idle.

Rejected:

- A superblock write per SYNC batch: a write per batch where records
  already carry the floor.
- The floor of superblocks and headers only, or stopping the floor at the
  bad record: both take corrupted durable records for a torn tail.
- Index records for the floor: a format element the sweep makes needless
  (decisions/recovery-by-full-scan).
- Serving an older row whose log has holes.
- Bounding freeing by the durable floor on media: it closes the residual,
  but a slot would wait for a later record or an idle write to carry the
  floor, where the sequence on media is enough for a crash.
- A status field of its own for the flushed sequence, with `durable` left to
  the SYNCs: recovery would still take flushed records for a torn tail.
- Flushing after every superblock write, where only a raised floor needs
  it; leaving the floor to the next flush.
