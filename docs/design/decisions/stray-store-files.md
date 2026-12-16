# A directory's existing log is recovered; stray clients files wait for a listing

Governs: `src/io/store.c`, `src/io/snapshot.c`, `tests/unit/store.c`
Formerly: 57, 92

NEW and JOIN refuse a directory only through its `log`. An existing log
is recovered under every start mode: one with records is reported to the
RECOVERY load as a recovered row, which makes the core fail NEW and JOIN
as `vsr.h` requires; an empty log is `NOT_FOUND`, so NEW or JOIN proceeds
over it
(decisions/recover-missing-log).

Stray `clients-*` files are neither refused nor removed yet: nothing lists
the directory. The rule they wait for: NEW and JOIN refuse a directory that
holds any `clients-*` file, failing the attach the way RECOVER reports
`NOT_FOUND`, and RECOVER unlinks every `clients-*` file the recovered log
does not reference. That work belongs to the snapshot module, through the
executor's `GETDENTS` record (decisions/directory-listing).

Why:

- Stray files mean an operator mistake or a half-created store, so
  refusing is the safe default.
- A CAPTURE whose record never committed leaves a clients file behind, so
  recovery is where it should be removed.
- A synchronous listing in the store would bypass the simulation, so the
  executor lists.

Rejected:

- Ignoring stray files: an operator mistake would go unnoticed.
- Listing through a synchronous `readdir` in the store: it bypasses the
  executor and so the simulation.
