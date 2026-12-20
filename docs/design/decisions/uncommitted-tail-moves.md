# A tail that nobody commits moves to the end of the log

Governs: `src/protocol.c`, `src/io/store.c`, `tests/lib/memory.c`, `tests/integration/full_log.c`

An uncommitted entry keeps the slot of its record and every later one. A short
replica, full member or witness, with nothing to apply, capture, publish or trim
therefore stores its tail again, from its first op to its last, in as many
STOREs as it takes (`move_poll` in `src/protocol.c`). Each holds one APPEND of
the next entries, at most `batch_entries` and `message_bytes`, and nothing is
truncated. Once the last piece is readable and the freeing floor has passed it,
every record of the tail is at the log's end, and the slots behind it free.

- **What an APPEND may name**: entries at the log's end, or entries the log holds
  already, all below its end. Those are stored again: the log, its end and the
  clients' index stay as they are, and only the record that holds them is
  another. One APPEND never does both. A store checks the op and the client of
  each such entry and refuses a mismatch as `CORRUPT`.
- **When a move begins**: the replica is short; its log holds only entries above
  the stored commitment, and at least one; a full member has applied everything
  and has no capture or results in hand; every entry is written, no STORE is out
  and no transfer compares or stores a chunk; and at least 8 STOREs went out
  since the last one that stored an entry, or since the start, or a TRUNCATE
  without entries did. That one leaves dead records behind the tail, so the move
  frees something at once. A group whose view stays may store nothing more that
  would count to 8.
- **After a start** a move is also due once without the 8 STOREs, but only while
  a transfer lacks room for the next entry (`target_starves`). The replica may
  have crashed between such a TRUNCATE and the end of its move, and what it
  recovers doesn't say so.
- **How it goes on**: one piece is out at a time, and the move covers the ops the
  log held when it began. A view change doesn't begin it anew: it goes on at the
  next op once nothing is out again. It ends before an entry a transfer replaced,
  skips one that was committed meanwhile, and stops once the replica has room.
  Entries the cache lacks are loaded first.
- **Each entry pays for its copy** when it is accepted: `entry` is two records
  with one maximal entry and `apply`, and each open op owes a `copy` until its
  result is stored. The open ops are bounded so that a finished move always
  leaves what the next one and the next 8 records need
  ([store-room.md](../io/store-room.md)).
- **In the io_uring host's store** the old record goes to the versions table like
  one a TRUNCATE removed, the freeing floor takes the least sequence of all
  retained entries, and a recovery that meets later ops first fills in the
  earlier ones and rebuilds the clients' index in op order.

Why:

- With nothing to apply or checkpoint, each view change stores a hard state that
  nothing frees, and the reserve runs out. Two members whose logs are full can
  even block each other: one lacks an entry of the other's log and has no room
  for it, so it never gets to NORMAL, and without it nothing commits.
- No revision lacks an entry: each piece only adds a second record of entries
  the log goes on holding, so a crash between two pieces brings back the whole
  tail. The old slots free only once no revision a crash can bring back needs
  them (decisions/freeing-floor).
- What the replica promised stays true: the entries, their views and its last
  normal view don't change, so what it acknowledged stays acknowledged.
- With n open ops whose records take X ≤ n × `copy`, a finished move leaves at
  least (slots − 1) × `usable` − X, which the bound on open ops makes at least
  `reserve` + n × (`apply` + `copy`). So moves can go on for ever, and a member
  one entry below the bound has room for one more after a move, which is what
  lets two short members go on.
- 8 STOREs keep a move from repeating without freeing anything: half the
  reserve's records are then spent, and 4 more pay for the two checkpoints.
- A starved replica stores nothing that would count to 8. Without the move after
  a start, one crash would leave a group that needs this member stuck. A move
  that a crash cuts short frees nothing, though, and its copies are spent
  (open/tail-move-crash-loop). So a start alone doesn't begin one: a member that
  isn't starved spends nothing, however often it restarts.

Rejected:

- One STORE with TRUNCATE, APPEND and HARD_STATE. A STORE takes only
  `batch_entries` entries, and the tail of a group that pipelines is often
  longer. Split over several, a crash after the first would lose entries the
  member acknowledged.
- A STORE that takes a longer tail. Each operation's memory, the largest record
  and with it the smallest segment would grow for this one case.
- Copies made inside the store, next to the core's records. The store would have
  to read cold entries before it can pack a STORE.
- One free slot kept for the copies instead of a `copy` for each entry. With
  segments of 64 MiB that slot would be idle in every log.
- A backup that becomes NORMAL with the part of the tail that fits. Its shorter
  log, with the newer last normal view, could win an election over an entry an
  earlier view committed.
- An acknowledgement of that part before it is NORMAL. The primary would commit
  with a vote that the next election doesn't rank by this view.
- A move that begins anew at each view change. It would use up the copies
  without freeing anything.
