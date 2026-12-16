# RECOVER removes stray clients files; NEW and JOIN refuse a directory that was used

Governs: `src/io/store.c`, `tests/unit/store.c`
Formerly: 57, 92

Once RECOVER has recovered a whole log and made it durable, it unlinks every
`clients-<id>` that the recovered checkpoint doesn't name, and every
`clients-<id>.tmp`. Without a log, or with a damaged one, it sets the clients
files aside instead (decisions/damage-is-a-lost-disk).

NEW and JOIN refuse a directory that holds a log with a record, a
`clients-<id>` or a file set aside, before they write anything
(decisions/wrong-options-refuse-the-start). An empty log alone is a creation
that a crash cut short, and they go on over it
(decisions/recover-missing-log). A replicated replica can lose every record
of its log and keep the clients file of a CAPTURE: a NEW start over that is
refused too, until a RECOVER has unlinked the file.

The store does both with a listing of the directory
(decisions/directory-listing), while it opens.

Why:

- A CAPTURE whose record never committed, or a DROP that a crash undid,
  leaves a clients file that nothing will ever name again.
- Once the recovered prefix is durable, no later recovery goes back to a
  revision that names another file, so what the recovered checkpoint doesn't
  name is not needed.
- A directory that was used under NEW or JOIN is an operator's mistake, and
  a false JOIN can lose a write (`vsr.h`).
- While the store opens, no capture, fetch or stream of the replica is under
  way, so no file in use can look like a stray.

Rejected:

- Unlinking the strays when there is no log: nobody can say what the lost
  log named.
- Leaving it to the core to refuse NEW and JOIN over a log: the store would
  have written the new run's superblock by then. The core still checks, for
  other adapters.
- The snapshot module doing it: the store decides when a log is whole, and
  owns the directory while it opens.
- Ignoring stray files: they would fill the disk, and an operator's mistake
  would go unnoticed.
