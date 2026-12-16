# A TRUNCATE waits for room in the versions table, and recovery keeps no older revision

Governs: `src/io/store.c`, `tests/unit/store.c`

The versions table keeps the entries a TRUNCATE removed until a RECLAIM
passes that TRUNCATE. It has `max_entries` rows, like the op ring.

- **Running.** A STORE whose TRUNCATE removes more ops than the table has
  free rows is held, and tried again like the other holds
  (docs/design/io/store.md "Packing"). It is the first check, so nothing has
  begun for a STORE held here: no base file load and no growth. While an
  accepted RECLAIM waits for the media, the store asks for its own flush, as
  it does for a STORE held for a slot (decisions/freeing-floor).
- **Recovering.** After each record it replays, the store clears the op
  ring below `log_begin` and drops every version, as a RECLAIM of that
  record's sequence would. `reclaim` and `reclaimed` still start at 0 after
  recovery, so when slots free doesn't change.

`version_add` finding no row is then an invariant failure. It completes the
STORE, or the recovery, `FAILED`.

Why:

- Nothing bounds the rows kept between two RECLAIMs: not the uncommitted
  suffix across views, nor the truncations made while an older revision is
  pinned. A full table is a schedule of a healthy group, and failing the
  STORE fences the replica.
- The hold ends:
  - One TRUNCATE removes at most the ops of the op ring, and a transaction
    holds at most one TRUNCATE, so its rows fit an empty table.
  - Every row goes at a RECLAIM past its truncation. The core truncates at
    most once in a round, and a round starts only once every transaction
    before it is safe (`drain_phase`). The truncations that filled the table
    are therefore safe already, and the RECLAIM past them waits neither for
    the held STORE nor for a SYNC of it.
  - What pins an older revision ends without this STORE. Loads, sends,
    captures and installs complete, idle transfer offers expire, and a view
    round gives up its own offer when its timer starts the next view.
- No load can name a revision older than the recovered one, so recovery has
  nothing to keep for one. A segment not yet freed can hold any number of
  ops truncated or trimmed long ago, all reclaimed while the store ran. Kept
  during the replay, they would fill the table or the op ring, and the log
  would be refused at every restart.
- A record replayed always has the room it had when it was packed: the
  RECLAIMs before it freed at most what the transactions before it left
  behind, and the replay has freed all of that.

Rejected:

- A bound on the rows stated by the core, and a table sized by it, smaller
  or larger: the core has no such bound.
- A larger table: no size is safe.
- Dropping rows and answering the loads that need them `RETRY`: a donor's
  load names the revision of its offer, so it would retry for ever.
