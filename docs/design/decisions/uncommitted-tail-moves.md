# A short replica stores its uncommitted tail again at the end of its log

Governs: `src/protocol.c`, `src/protocol.h`, `src/io/store.c`, `src/io/store.h`, `include/vsr.h`, `include/vsr-io.h`, `tests/lib/memory.c`, `tests/lib/memory_cluster.c`, `tests/integration/full_log.c`, `tests/integration/full_disk.c`

An uncommitted entry keeps its slot and every later one (decisions/freeing-floor).
With nothing to apply or checkpoint, each view change then stores a hard state
that nothing frees. So a replica, full member or witness, that is short stores
the entries of its log again, from the first op to the last, a piece at a time.

- **What an APPEND may name.** Entries at the log's end, or entries that the log
  holds already, the same in every field and all below its end. Those are stored
  again: the log, its end and the clients' index stay, and only the record that
  holds them is another. One APPEND never does both. A store checks the op and
  the client of each and refuses a mismatch as CORRUPT; it need not compare the
  bytes.
- **When a move begins**, in any state: the replica is short; its log holds only
  entries above the stored commitment, at least one, so nothing is left to apply,
  capture, publish or trim; every entry is written, no STORE is out and no
  transfer compares or stores a chunk; and at least 8 STOREs went out since the
  last one that stored entries, or since the start.
- **How it goes on.** Each piece is one STORE of one APPEND of the next entries,
  at most `batch_entries` and `message_bytes`, and one is out at a time. Entries
  the cache lacks are loaded first. A move covers the ops the log held when it
  began; a view change doesn't begin it anew, it goes on at the next op. It ends
  before an entry that a transfer replaced, skips one that was committed, and
  stops once the replica has room.
- **The room pays for it.** Each entry owes a `copy`, one record with one largest
  entry, until its result is stored, and no more ops are open than a move of them
  all leaves room behind (store-room.md).
- **In the io_uring host's store** the old record of an op named again goes to the
  versions table, like one a TRUNCATE removed, for the revisions that still read
  it. The freeing floor takes the least record of all retained entries. A
  recovery fills in an op it meets inside the header's bounds before its earlier
  records, and rebuilds the clients' retained entries as if it had read them in
  order. The stored form doesn't change.

Why:

- Two short members can block each other: one lacks an entry of the other's log
  and has no room for it, so it never gets to NORMAL, and without it nothing
  commits. A move frees the slots behind the tail, which gives it that room.
- It is safe: each piece only adds a second record of entries the log goes on
  holding, so a crash between two pieces brings back the whole tail, and the old
  slots free only once no revision a crash can bring back needs them. What the
  replica promised for those entries stays true: they, their views and the last
  normal view don't change.
- It never runs out. With n open ops whose records take X bytes, X at most
  n × `copy`, a finished move leaves at least (slots − 1) × `usable` − X. The bound
  on open ops makes that at least `reserve` + n × (`apply` + `copy`): what the
  next 8 records and the next move need.
- 8 STOREs: fewer would move the tail again and again without freeing anything.
  Of the reserve's 16 records, 8 are then spent and 4 more are the two
  checkpoints'.
- A view change that began the move anew would use up the copies before any slot
  frees.

Rejected:

- One STORE with TRUNCATE, APPEND and HARD_STATE. A STORE takes only
  `batch_entries` entries, and a pipelining group's tail is often longer. Split
  over several, a crash after the first would lose entries the member
  acknowledged.
- A STORE that takes a longer tail. Each operation's memory, the largest record
  and with it the smallest segment would grow for this one case.
- Copies made inside the store, next to the core's records. The store would have
  to read cold entries before it can pack a STORE.
- One free slot kept for the copies instead of a `copy` for each entry. With
  segments of 64 MiB that slot would be idle in every log.
- A backup that becomes NORMAL with the part of the tail that fits. Its shorter
  log, with the newer last normal view, could win an election over an entry that
  an earlier view committed.
- An acknowledgement of that part before it is NORMAL. The primary would commit
  with a vote that the next election doesn't rank by this view.
- Not storing a view that the last one stored excludes, or a hard state that
  replaces the one before without a new record. Both leave two short members
  waiting for each other.
