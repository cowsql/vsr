# Recovery loads the anchor's clients file through the snapshot module

Governs: `src/io/snapshot.c`, `src/io/store.c`, `src/io/store.h`, `tests/integration/snapshots.c`, `tests/unit/snapshot.c`
Formerly: 90

- At recovery a full member with a named anchor asks for its clients file through
  `base_wanted`, kind RECOVERY. The snapshot module feeds the file through
  `base_begin`, `base_record` and `base_end`, which applies the merge at
  once, then calls `base_resume`.
  No file is expected after a RESTORE that cleared the anchor.
- A base file the module cannot find is `CORRUPT`, never an empty table:
  the store asks for one only for a FULL replica's recovery or a held
  transaction whose role is FULL (decisions/base-files).
- A replayed PUBLISH, or a witness's, of an id other than the current base
  makes that id the base at the PUBLISH's sequence. The merge lowers the
  base below the records the file does not cover (decisions/base-files).
- A log with records but no identity or hard state is `CORRUPT`, and so is
  a superblock whose identity contradicts the replayed one.
- Under RECOVER a `CORRUPT` end doesn't reach the core: the log is set aside
  with its clients files (decisions/damage-is-a-lost-disk).

Why: The snapshot module owns the file and its reader
(decisions/joint-snapshot-ops), so recovery asks for the file as a held
RESTORE does. The log carries no capture sequence for a published
snapshot, and the merge's lowering rule makes the PUBLISH's own sequence
safe. The core cannot use a row without an epoch.

Rejected: Reading the file in the store: the module owns the file and its
reader. Recording the capture sequence in the PUBLISH record: the lowering
rule makes the PUBLISH's sequence safe without it. A missing file read as
an empty table: a replica could come up FULL with an empty client table,
and a request it had completed could run again.
