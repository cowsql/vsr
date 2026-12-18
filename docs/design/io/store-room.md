# Room in the store

Covers: nothing; [store.md](store.md) covers the store's files and links this doc.
Contract: `include/vsr-io.h` "Replicas and the store"; `include/vsr.h` (ROOM and CLIENT_ROOM)
Tests: `tests/unit/store.c`, `tests/unit/engine.c`, `tests/integration/log_room.c`, `tests/integration/full_disk.c`, `tests/integration/engine.c`, `tests/integration/full_log.c`

## Purpose

Only a checkpoint lets slots free, and a checkpoint needs records of its own. So
the store always keeps room in the log for one, and tells the core how many
entries and how many new clients it takes beyond that. The core obeys the two
numbers (decisions/host-reports-room): without room for an entry it takes none,
and takes a checkpoint by itself (decisions/full-log-takes-a-checkpoint). This
doc gives the store's arithmetic, the growth ahead of need, what a log without
room does to get some, and the engine's part.

## Invariants

1. **What the number promises, the log has.** While the core stores no more
   entries than the last number allowed, each with its commitment and its
   result, and then a checkpoint, no STORE needs a slot that isn't there. Slots
   that only a growth would add are never counted.
2. **No number counts a STORE twice or not at all.** A number counts beyond every
   STORE the store accepted, the held ones included. The engine gives it before
   the other events of a step, and again after every STORE, the same one too.
3. **A log without room needs no STORE to get some.** A slot that nothing needs
   any more frees at the next poll of the store, whatever kept it.
4. **What the log brings has a place in the client table**, whatever the core
   was told (decisions/core-admits-clients).

## How it works

### The room for entries

`vsr_io_codec_record_costs` gives the worst case of each kind of record, and
`store_costs` rounds it up to blocks, since a write or a wrap may pad after any
record:

| Cost | What it pays for |
| --- | --- |
| `record` | a record without entries, results or manifest |
| `apply` | what an entry in the log still costs: a record with its commitment, and one with its result |
| `copy` | a record with one maximal entry: what storing an entry again costs (decisions/uncommitted-tail-moves) |
| `entry` | a new entry: its own record, the `copy` it owes, and `apply` |
| `reserve` | 16 `record`s and two manifests: two checkpoints, and a start, a recovery or a few view changes between them |
| `usable` | what a slot takes for sure: `segment_bytes` less the segment header, one largest record and a block |

`vsr_io_store_entry_room` is then

```text
takes = rest of the current segment, if it still takes a largest record
        + usable for each slot that is FREE, FREEING or FLUSHING
open  = ops of the log without a stored result
owes  = held STOREs + reserve + (apply + copy) for each open op
most  = ((allocated slots - 1) * usable - reserve) / entry
room  = (takes - owes) / entry, at least 0, and at most most - open
```

and never more than the op ring has rows for: `max_entries` less the ops from
`retained_begin` to the log's end, with the held STOREs applied (`log_ahead`).

- A slot is sealed when the next record doesn't fit, so it always takes all but
  the largest record there is. For the same reason the rest of the current
  segment counts only while a largest record fits it.
- An entry is paid for whole when it is accepted. Its result and commitment are
  owed until they are stored, so an entry that is appended lowers the number by
  one at the most.
- A witness stores no results. It owes one `record` and one `copy` for each op
  above the commitment it stored.
- `most` bounds the open ops so that a move of the whole tail always leaves room
  behind it for the next move and the reserve: once every other slot has freed,
  the open ops' records take at most `open * copy`. The rest of the current
  segment doesn't count there, since a move doesn't give it back.
- It is 0 until the store is `READY`. A fenced store gives `UINT64_MAX`, no
  limit: the next STORE tells the core, which would otherwise wait for room that
  never comes.

### The room for clients

`vsr_io_store_client_room` is `max_clients` less the entries of the client table.
There is no number before `READY`, nor while a STORE with entries is held: the
store hasn't looked at its clients, and the core has counted those it proposed.

The table takes twice `max_clients` entries. The core's admission keeps each
history within `max_clients`, and a replica holds two at the most: its own suffix
and the one that replaces it. Completed records are never more than
`max_clients`, in a STORE, a checkpoint and a recovery alike: more
come from a replica with another limit (`clients_check`), and are refused.

### Growth ahead

While the file has fewer than `max_segments` slots, the store asks for the next
one as soon as less than `usable + entry` is left of `takes - owes`, or the open
ops come within `usable / entry` of `most`, which a slot more raises
(`growth_due`): about one slot before the room is 0. Traffic goes on
meanwhile. A growth that fails waits like any other
([store.md](store.md) "Failed operations of a running store"), and the log goes
on in the slots it has. One that is not out is dropped once no STORE waits for it
and it isn't due any more.

### A log without room

`room_make` ends every poll of a `READY` store. It frees what it can, so a slot
that a LOAD, a capture or a write kept is free at the poll after that ended, and
asks for a growth that is due. While the room is 0 it also asks for the flush
that a RECLAIM or a base term waits for (decisions/freeing-floor). With some room
it leaves that to the store's own cadence, and no traffic pays for it.

### A tail that nobody commits

A short replica with nothing to apply or checkpoint stores its uncommitted tail
again at the log's end, a piece at a time, and the slots behind it free
(decisions/uncommitted-tail-moves). An APPEND that names held entries again
raises no end and takes no room: each one's `copy` was counted with it.

### The smallest log

After a checkpoint of everything, all slots but the current one free.
`vsr_io_store_check` therefore refuses, with `ELIMIT` and before any file is
touched, unless

```text
(segments - 1) * usable >= reserve + entry
```

`include/vsr-io.h` "The smallest log" gives it in terms of the options.

### The engine's part

`room_events` (`src/io/loop.c`) puts the two events in front of a step's array
when they differ from what the core was last given, or when a STORE was accepted
since: the core takes each STORE it emits off both numbers, so an equal number is
news to it. Neither is offered while the last step left ops in the core, since
the STOREs among them are in neither count. `vsr_io_store_status.room` is the
last number the core took.

## Edges

- **Core**: what it does without room is in decisions/host-reports-room and
  [transfer.md](../core/transfer.md).
- **Codec**: `vsr_io_codec_record_costs`, and the record and header limits.
- **Engine**: [engine.md](engine.md) "The step loop".
- **Snapshot module**: a capture's table and a base file hold completed records,
  so at most `max_clients`.

## Failure handling

A STORE that needs a slot when none can free still fails `FAILED`, which fences
(decisions/freeing-floor). The reserve, the copies and the move of an
uncommitted tail keep normal work from getting there
(decisions/uncommitted-tail-moves). What gets there is a member that can't take
a checkpoint or move its tail while its group goes from view to view: it calls
for none itself (decisions/stuck-disk-stands-aside). So does one that crashes
again and again, each time inside a move (open/tail-move-crash-loop).

## Tests

- `tests/unit/store.c`: the costs (`test_costs`), the rule of the smallest log
  (`test_check_room`), a table worked out by hand (`test_room_cases`), held STOREs (`test_room_held`), random
  runs of the largest records that must fit (`test_room_fits`), slots that free
  without a STORE (`test_slot_frees_alone`, `test_room_spares_flush`), the growth
  (`test_growth_ahead`), two histories of clients
  (`test_restore_two_histories`), and moves of the longest tail of the largest
  entries that never fail a STORE (`test_move_room`).
- `tests/unit/engine.c`: the events' order and repetition (`test_room_first`),
  requests refused and accepted at the client limit, and an attach to a log too
  small.
- `tests/integration/log_room.c`: groups of three whose log or index fills by
  traffic, the smallest log among them, a growth that is held, and a disk that
  refuses every growth. On the smallest log, a backup whose uncommitted entries
  fill the bound on open ops replaces them by the next primary's
  (`test_stale_entry`).
- `tests/integration/full_disk.c`: an index that fills while a disk is full or
  fails, 120 restarts of a log with room for two entries, and 30 of a member that
  can't capture while the others have, and the smallest log while a member of
  three is away, for 300 of the largest requests, and a member cut off with an
  uncommitted tail for 2,000 view timeouts, which stores its next view once and
  nothing more (`cut`).
- `tests/integration/full_log.c`: two short members whose logs block each other
  go on once a tail moved (`tail_block`).
- `tests/integration/engine.c`: a ninth client gets `LIMIT` while eight go on,
  and a backup whose table is full answers `NOT_PRIMARY` and packs what comes
  (`admission_case`).

## Known limits

- A member that stores record after record without any checkpoint and can't move
  its tail, because it can't read it, uses up what is kept back. It stores one
  for each view its group goes to, and calls for none itself
  (decisions/stuck-disk-stands-aside).
- A log near the smallest takes a checkpoint for every few entries. A NORMAL
  member without room never waits long for one: it has acknowledged all it holds,
  so its primary commits that, also when the group needs this very member, and
  then there is something to capture. One that catches up acknowledges nothing
  yet. With nothing to replay or capture it moves its uncommitted tail, and then
  has room for the entry it lacks (decisions/uncommitted-tail-moves).
- The bound on open ops is a little lower than the room alone: a log of a few
  slots takes few open ops, perhaps one.
- A witness without room waits for the checkpoints of `f + 1` full members
  (open/store-short-witness-waits).
