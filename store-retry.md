# The store waits for a full or failing disk

Status: draft. The goal's plan. Each change that builds a section moves what
lasts into `docs/design/` (the area documents in the present tense, one decision
per file with its reasons and the rejected options) and the public contract. No
lasting document names this file.

The rule the goal installs: **a disk that is full or fails for now makes a
replica wait, never fail. It answers again when the disk works, with no
restart.** Both durability modes behave alike.

## 1. Which failures pass

The classes are those an open already uses (`vsr_io_store_fault`,
`src/io/store.c`). While the store runs (state READY):

| Class | errno | A write, flush, growth, superblock | A read |
| --- | --- | --- | --- |
| SHORTAGE | ENOMEM, EAGAIN, EMFILE, ENFILE | again | again |
| ROOM | ENOSPC, EDQUOT | again | again |
| RANGE | EIO, ENODATA, EILSEQ, EBADMSG, EUCLEAN | again | again |
| ERROR | anything else | fails the store | fails the store |

A short count of a write is a RANGE failure with `EIO`. There is no limit on the
number of tries or on the time.

ERROR stays fatal because waiting can't end it: the file or the descriptor is
unusable and only a new start helps. `EROFS` is one of them on purpose. A file
system that turned itself read-only after an aborted journal needs a check and
a remount, and the descriptor does not survive that.

A read that returns bytes whose checksum doesn't match is damage, not a failure
of this table. It stays `CORRUPT` and stops the replica, as today.

What an open does with each class doesn't change (`docs/design/io/store-open.md`).

## 2. Writing again

### 2.1 Delay

Three waits, independent of each other: the **write path** (record and header
writes, superblock writes, flushes), the **growth** (FALLOCATE), and the **cold
reads** (section 8). A failure in one never holds another: a growth that meets
ENOSPC doesn't stop writes into the slots there are.

Each wait starts at 10 ms, doubles to at most 1 s, and goes back to its start
once nothing of its kind that failed is left. The first success of its kind is
not enough: the rewrites between two tries of a flush succeed, and a flush that
keeps failing would be tried every 10 ms. The delay counts from the first poll
after the failure, like the wait of an open.

### 2.2 A failed write

- It goes out again after the delay: the same ring bytes to the same blocks.
- Never while the first try is still out: an operation is tried again only once
  its completion arrived.
- While the write path waits, the store issues no other write, superblock or
  flush. Writes already out complete normally. After the delay the failed ones
  go out alone, and nothing new is issued until they have succeeded.
- `written` follows the contiguous completed prefix, as today, so it stops
  before the failed write. Nothing above it counts as written.
- A failed superblock is written again into the same copy, since the other copy
  is the good one.

### 2.3 A failed flush (FDATASYNC mode)

After an fsync that failed, Linux marks the pages clean: a later fsync that
succeeds says nothing about them. So the data must be written again before the
next flush.

- The store keeps the ring offset up to which every byte is covered by a flush
  that succeeded, the **unflushed floor**. A flush covers the written prefix at
  its issue.
- **The ring keeps every unflushed byte.** In FDATASYNC mode the ring's floor is
  the unflushed floor, not the written one. In DSYNC mode the two are the same.
- When a flush fails: no new write goes out until those in flight have
  completed. Then, after the delay, everything from the unflushed floor on is
  written again, to the same blocks, and `written` goes back to `flushed` until
  it is. If a superblock was written since the last good flush, one is written
  again too, and a slot that waited for that flush (FLUSHING) waits for the new
  superblock's flush.
- A segment whose header is written again keeps its phase.
- A flush is asked for early enough that the ring never stops for it: when the
  unflushed bytes pass half the ring, and whenever a STORE is held because
  unflushed bytes would be overwritten.

Trap: an extent trimmed by `ring_reserve` no longer begins with its segment's
header though its `header` flag may say so. Today no trimmed extent is ever
issued again. With this section one can be, if the unflushed floor falls on its
new beginning.

### 2.4 Growth

A FALLOCATE that fails waits and is asked for again. A STORE that was held for
the new slot takes one that frees meanwhile. The superblock that names a new
slot follows 2.2.

### 2.5 Holding back

Past `write_behind_bytes` unwritten the store packs no STORE, in both modes and
for as long as it takes. The core then has uncompleted STOREs and stops taking
writes through its own limits. Nothing is dropped and nothing is served from
memory alone: `on_write_error`, `enum vsr_io_write_error` and the memory-only
mode go away. (The owner's choice. CONTINUE promised to keep serving from
memory, but a replica that does so acknowledges entries that a restart loses.)

### 2.6 A STORE that needs a slot

A STORE waits while anything that is under way can free a slot without a later
STORE:

- a growth, including one that waits for the disk;
- a slot being freed (FREEING, FLUSHING);
- a floor term that waits for the media (a RECLAIM, a client base change);
- a capture that keeps its floor (`capture_floor`);
- a queued or running load that reads from the slot;
- the slot's own unwritten bytes, when nothing else keeps it.

Only when none of these exists and every slot of `max_segments` is in use does it
complete FAILED and fence the store, as today. Section 4 makes the core never get
there. The failure stays because the alternative is a replica that hangs for ever
without a reason in its status.

### 2.7 Status

`waiting` in `struct vsr_io_store_status` covers the running store as it does the
open: the errno of the failure the store waits out, as a positive number, or 0.
With several waits it names the write path's, else the growth's, else the
reads'. The engine reports a change of it with a STATUS op, as for an open.
`error` is the errno that failed the store, and 0 for a store that only waits.

`room` (section 4) is the number of entries the log still takes. 0 with `waiting`
0 means that the log waits for a checkpoint.

### 2.8 Stop

A replica that stops doesn't sit out a delay. The store tries each failed
operation once more at once. If that fails too, the store fails: every held op
completes FAILED and the detach can end. An operation the kernel never completes
(a hung disk) still holds the detach, as today.

## 3. Starts and recoveries store little

A start and a recovery must not fill the log by themselves, or a log without one
new entry fails after enough of them.

- **A selection that failed waits `retry_ns`** before the next round asks its
  peers, whatever its goal. A primary elect goes to the next view at once: it is
  another member's turn.
- **A hard state equal to the last one issued isn't stored.** The core keeps a
  copy of the last one issued, because the status doesn't tell: `replay_phase`
  stores NORMAL while the status still says RECOVERING.
- **A replay doesn't store again the client records that the log holds.** The
  recovered row says through which op it holds them (`clients_through`).
- **No RESTORE of the checkpoint that is already published**, held locally and
  on media, in an unchanged role: the image is installed and the suffix
  replayed.
- **A recovery keeps what its own log holds.** When the source offers a newer
  checkpoint than the local one, but the replica's log holds the very entry that
  checkpoint closes with, its role doesn't change, and its own checkpoint is
  there (held locally and on media, or none at all with a log from op 1), it
  installs its own and replays its own log, with no RESTORE. Other transfers
  already keep their prefix so (`anchor_retained`); a recovery doesn't, because
  it rebuilds. The reason is room: a RESTORE drops the client records above its
  op, and the replay stores them all again, up to two records for each op, while
  the entries above it keep every slot. A member whose captures failed for a
  while, so that the group's checkpoint is newer than its own, would fill its
  log by one restart. This holds in a STEADY epoch only. A recovery inside a
  handoff, and an epoch transfer, adopt the newer checkpoint: a replay can't
  pass a CHECK_EPOCH before the epoch is STEADY, and the handoff ends only after
  the replay (`open/check-epoch-blocks-transfer`).
- **The closing entry is known by its op, its view and the epoch the checkpoint
  names**, not the epoch the replica is in now. This goes for every transfer, a
  witness's included: a checkpoint from before the last RECONFIGURE counts too.

Rejected: setting a full but undamaged log aside. In a group of one it is the
only copy. Also moving live records to new segments inside the store: it breaks
the chain of sequences and needs a new file format.

## 4. Room for one checkpoint

Only a checkpoint lets slots free, and a checkpoint needs records of its own. So
the log always keeps room for one: before that room is touched, the core takes no
new entry and starts a checkpoint.

**The store owns the arithmetic, the core only obeys two numbers** (the events of
`contracts.md`): how many more entries the log takes, and how many more clients
the table takes. The core knows neither bytes nor slots.

### 4.1 The numbers

All sizes are worst cases from the core's limits.

- `record`: a record without entries, results or manifest: its header, a hard
  state with two memberships, padded to a block.
- `apply`: what an entry in the log still costs until it is applied: two records
  (its commitment, its result) and `result_bytes`.
- `copy`: one record with one maximal entry. Each entry in the log owes one until
  its result is stored: it pays for storing the entry again (section 5.1).
- `entry`: what a new entry costs: its own record, as large as a `copy`, plus the
  `copy` it owes, plus `apply`.
- `reserve`: 16 `record`s and two manifests. The records pay for two checkpoints
  (PUBLISH and TRIM each) and for those of a start, a recovery or a few view
  changes between them.
- `usable`: what a slot surely takes: `segment_bytes` less the segment header,
  one largest record (the next one may not fit) and a block.
- **Guaranteed room**: what is left of the current segment if it still takes a
  largest record, plus `usable` for every allocated slot that is free or being
  freed, less the held STOREs. Slots that only a growth would add don't count:
  the disk may be full.
- **Open**: the ops of the log whose result isn't stored; in a witness those above
  the commitment it stored.
- **Need**: `reserve` + (`apply` + `copy`) for each open op. A witness stores no
  results. It owes one `record` + `copy` for each, since each may still cost a
  commitment record.
- **Open at most**: ((allocated slots − 1) × `usable` − `reserve`) / `entry`. The
  guaranteed room also counts the rest of the current segment, which the log
  doesn't get back when the open entries move. Without this bound a move could
  leave less than the next one needs (section 5.1).

A RESTORE below results that are stored raises the need at once, by more than it
frees. No arithmetic can keep room for that, so the core doesn't issue one while
the replica still holds its own checkpoint and the entry that the newer one
closes with (section 3). Inside a handoff it still does: a known gap (section 7).

Entries the log takes = (guaranteed room − need) / `entry`, at least 0, and never
more than *open at most* − open, nor than the rows left in the op index
(`max_entries`). The store reports 0
until it is READY. A fenced store reports no limit (`UINT64_MAX`), in the status
too: the next STORE then tells the core why, which would otherwise wait for room
that never comes.

**Slots free without a STORE that asks.** At room 0 the core sends no entry, and
after its checkpoint perhaps no STORE at all. So the store must not leave the
freeing to the next STORE that needs a slot. It frees what it can at every poll,
whatever the room, and reports the new room. The flush that a floor term waits
for costs something, so the store asks for it early only while the room is 0.
Otherwise a load that is queued while the RECLAIM arrives keeps its slot for
good, and the replica waits for ever with a log that is empty.

### 4.2 Growth ahead

While slots may still be added, the store asks for a growth as soon as the
guaranteed room less the need is under `usable` + `entry`, so that the growth is
out before the room is 0. It does the same when the open ops come within one slot's
worth (`usable` / `entry`) of their bound, which a slot more raises. So a log that
can grow does so before the core has to stop, and a growth that fails is retried
(section 2.4) while the log goes on with what it has.

### 4.3 The smallest log

After a checkpoint with everything applied, all slots but the current one free.
So an attach is refused with ELIMIT unless

    (segments − 1) × usable ≥ reserve + entry

that is, unless at least one op may be open. The files are not touched: the refusal precedes the open. The public header says
how to work it out.

### 4.4 What the core does

With room 0, or fewer entries than it has at hand:

- a primary proposes nothing, NOOPs included; the requests wait in their routes.
  Once all `pending_requests` routes wait, it refuses further requests and client
  queries with AGAIN;
- a backup takes the part of a PREPARE that fits, drops the rest, and keeps its
  commitment at or below its log's end; the primary sends the rest again after
  `retry_ns`. Until `view_timeout_ns` after the last PREPARE it cut, messages
  past its log's end are no gap. After that they start a catch-up: the way out
  when the primary has trimmed those entries, or when its steady traffic keeps
  putting the resend off;
- a transfer appends only what fits (section 5).

Records that bring no entry (hard states, results, PUBLISH, TRIM, RESTORE) are
never held back: the reserve is theirs.

Rejected: a reserve the store enforces by holding STOREs. A held STORE holds the
PUBLISH behind it too, since sequences are packed in order.

## 5. The checkpoint of a full log

**Short** means: the host reported room, and it is 0.

A short replica in the FULL role takes a checkpoint as soon as it has applied
anything since the last one, all results are stored and the application is free,
in whatever state it is:

- NORMAL, or any state without a transfer running: at once. If that checkpoint
  made no room, because entries past it hold the log, one more follows once
  everything in the log is applied, and then none until the host has reported
  room. The reserve pays for two;
- a start: after its replay, before it goes on as NORMAL;
- a recovery or another transfer: after its replay, before it stores NORMAL; and
  between two chunks, when the next one doesn't fit and there is something
  applied to capture. The fetch goes on after the new checkpoint: its entries are
  committed, so they equal the source's.

The start or the transfer waits for that checkpoint. A capture that fails is
tried again as today, so a replica whose disk is too full for the snapshot waits
there. That is better than going on: each start that skipped it would eat the
reserve, and then the log is full for good.

The capture of a short replica needs less free memory than an ordinary one: the
requests that wait for room hold the rest, and would hold it for ever.

**A transfer that doesn't fit replays what it has proven.** A recovery has
applied nothing when its fetch stops, and another transfer may hold entries it
never heard were committed. Both hold more than they know: the fetch has compared
every entry below its position with the source's, so those up to the source's
commitment are committed. It is the commitment that a stored chunk records
already.

- So a fetch that stops for lack of room first raises the commitment to the
  lesser of the source's and the last op before the fetch position, and replays
  its own log through it. Results that are stored already aren't stored again,
  and the need of section 4.1 covers the others.
- Then there is something to capture: the replica takes its checkpoint, the log
  empties, and the fetch goes on where it stood. Until its end the application
  is fenced again.
- With nothing to capture even so, it waits `retry_ns` for the host to report
  room. Then it gives up the selection and asks again after `retry_ns`: what
  holds its log isn't committed at the source either, and the next offer tells
  when it is. It never adopts the source's checkpoint for want of room: a member
  that holds the closing entry can replay through it. The one thing that stops
  that replay is a CHECK_EPOCH of an epoch that isn't STEADY here. A member
  between INSTALLED and STEADY asks again until it is, which doesn't wait for
  the transfer; in a handoff the next round adopts a donor's newer checkpoint.
- The limit of two checkpoints in one short period holds in state NORMAL only. A
  transfer may take one for each part that the source commits (section 7).
- A primary elect in that place waits for its election timer instead: each view
  it left sooner would cost every member a record.

A witness has no state to capture. It frees by the full members' checkpoints and
takes no entries until then. While short it publishes such a checkpoint as its
remote anchor during a round too: one whose whole log is committed would
otherwise go from round to round and never trim.

### 5.1 A tail that nobody commits moves to the end of the log

An uncommitted entry keeps its slot and every later one. With nothing to apply
or checkpoint, each view change then stores a hard state that nothing frees.
Two members whose logs are full can even block each other: one lacks an entry of
the other's log and has no room for it, so it never gets to NORMAL, and without
it nothing commits.

So a short replica, full member or witness, stores its tail again, from its first
op to its last, in as many STOREs as it takes. Each holds one APPEND of the next
entries, at most `batch_entries` and `message_bytes`, and nothing is truncated.
Once the last one is readable and the RECLAIM has passed it, every record of the
tail is at the log's end, and the slots behind it free.

**What an APPEND may name.** Either entries at the log's end, as before, or
entries that the log holds already, the same in every field and all below its
end. Those are stored again: the log, its end and the clients' index stay as they
are, and only the record that holds the entries is another. One APPEND never does
both. This is the contract of every host's store. One that keeps its entries in a
table writes the same rows again.

**When.** A move begins when all of this holds, in whatever state the replica is:

- it is short, and there is nothing to apply, capture, publish or trim: the log
  holds only entries above the stored commitment, and at least one;
- every entry of the log is written, no STORE is out, and no transfer is
  comparing or storing a chunk;
- at least 8 STOREs were issued since the last one that stored an entry, or since
  the start. Otherwise it would repeat without freeing anything. 8 of the
  reserve's 16 records are then spent and 4 more are the two checkpoints'. Each
  entry brought the room for its copy.

**How it goes on.** One piece is out at a time. A move covers the ops that the log
held when it began. View changes don't begin it anew, or it would use up the
copies without freeing anything: it goes on where it stood, as soon as the second
condition holds again. An entry that a transfer replaced meanwhile is at the
log's end already, so the move ends before it. One that was committed meanwhile
needs no copy. The move stops for good once the replica isn't short any more.

Entries that the cache lacks are loaded first, a piece at a time. A member that
can't read waits there: its log can still fill (section 7).

**Why it is safe.** No revision lacks an entry: each piece only adds a second
record of entries that the log goes on holding, so a crash between two pieces
brings back the whole tail. The old slots free only once no revision that a crash
can bring back needs them (the freeing floor). What the replica promised for those
entries stays true: they, their views and the last normal view don't change.

**Why it never runs out.** With n open ops and their records of X bytes, X at most
n × `copy`, a finished move leaves at least (slots − 1) × `usable` − X. The bound
on the open ops makes that at least `reserve` + n × (`apply` + `copy`), which is
what the next 8 records and the next move need. So moves can go on for ever. A
member with one entry less than that bound also has room for one more entry then,
which is what lets two short members go on.

**In the io_uring host's store:**

- A LOG load at an older revision still finds the old record: it goes to the
  versions table like one that a TRUNCATE removed, and waits for rows there like
  it. A REQUEST load at a revision older than a move gets RETRY instead (the
  store marks its clients' index reindexed), as for a rebuilt index.
- Sequences no longer rise along the op ring, so the freeing floor takes the
  least of all retained entries, not the first one's.
- A recovery may begin at a segment whose first entries are from the tail's
  middle, and meet the earlier ones later. The segment header names the log's
  bounds, so an APPEND inside them fills in or replaces, and the check at the end
  that no op is missing stays as it is. The clients' index must come out the same
  as if the entries had been read in order.
- The stored form doesn't change.
- Shown, not only argued (2026-12-18): the two blocked members of the
  in-memory host's test go on, and crashes between pieces recover the whole
  tail with the same clients' index. The block once seen over the whole library
  at one seed no longer forms there once each entry pays for its copy, with or
  without moves; no other seed was sought.

Rejected:

- One STORE with TRUNCATE, APPEND and HARD_STATE. It needs no new rule for hosts,
  but a STORE takes only `batch_entries` entries, and the tail of a group that
  pipelines is often longer. Split over several, a crash after the first would
  lose entries that the member acknowledged.
- A STORE that takes a longer tail. Each operation's memory, the largest record
  and with it the smallest segment would grow for this one case.
- Copies made inside the store, next to the core's records. The store would have
  to read cold entries before it can pack a STORE.
- Keeping one free slot for the copies instead of a `copy` for each entry. With
  segments of 64 MiB that slot would be idle in every log.
- A backup that becomes NORMAL with the part of the tail that fits. Its shorter
  log, with the newer last normal view, could win an election over an entry that
  an earlier view committed.
- An acknowledgement of that part before it is NORMAL. The primary would commit
  with a vote that the next election doesn't rank by this view.

## 6. Clients

Today `vsr_io_submit` admits clients into the table on any replica, with a flag
per client, and refuses with ELIMIT. A backup's own admissions can take the
places of clients its log brings, and then a healthy replica fails.

- **The core admits.** The primary answers `VSR_REPLY_LIMIT` to a request of a
  client that has no completed record and no retained request, when the table
  takes no more clients. It counts the new clients it has proposed but not yet
  stored.
- The admission at submit, its flag and its hand-over go away. `vsr_io_submit`
  returns no ELIMIT for a client any more.
- **What the log brings always has a place.** A table of `max_clients` takes up
  to twice as many rows. The primary's rule bounds each history to
  `max_clients`, and a replica holds at most two at a time: its own divergent
  suffix and the history that replaces it.

Rejected: an admission flag that survives a BUSY reply. It needs a rule for
clients that never come back. The core's count needs none.

## 7. What stays out

- **An uncommitted tail that can't be read** isn't moved (section 5.1). Each view
  change of that member still spends the reserve, and its store fails in the end.
  Recorded as open, with the member whose cold reads fail (below).
- **Crashes in the middle of a move**, again and again. A start doesn't know how
  far the move got and begins a new one after 8 STOREs, so each such crash costs
  up to the copies made before it. Not shown; recorded as open.
- **A witness with a smaller log than the full members** can wait long for their
  checkpoints. It needs those of `f + 1` full members. With `f = 1` and one
  witness those are all the full members, so while one of them is away the
  witness's log only fills, and once it is full the group commits nothing until
  that member is back. Answers resume then, and nothing fails as long as the view
  stays: each view change meanwhile stores a hard state out of the reserve, and
  once that is used up the witness fails. Recorded as open.
- **A transfer whose source commits slowly**, while the uncommitted entries hold
  nearly the whole log, takes a checkpoint for each part and can use up the
  reserve (`open/transfer-checkpoints-unbounded`). The limit of normal work
  would let two members wait for each other, so it isn't applied.
- **A recovery inside a handoff** still drops and stores again the results above
  the group's newer checkpoint (`open/check-epoch-blocks-transfer`).
- A primary whose disk fails keeps its role: no step-down here.
- **A member whose cold reads fail or hang for longer than a view timeout**
  keeps the group changing views (`open/store-failing-read-churns-views`): as
  primary it sends nothing to a peer whose entries it still loads, and in a view
  change that needs an entry of its log it never gets to NORMAL. Hot loads that
  pass a cold read, and a member that stays in its view, are the step-down
  goal's. What must hold here: the members whose disks work don't fail, however
  long it lasts. Each view change stores a hard state, and the checkpoint of a
  short replica (section 5) frees them. The member that can't read can't take
  that checkpoint either, so its own log can still fill in the end.

## 8. Reads, base loads and snapshot syncs

- **A cold read** that fails for a passing reason (section 1) is issued again
  after the reads' delay, with no limit. The LOAD stays queued and completes when
  the read works. The loads queued behind it wait, as behind any cold read today.
  The store's writes and flushes go on, but a primary takes no new request
  meanwhile: the core loads the client's record for each one, behind that read.
- **A CLIENT load that needs the base file while none is open** completes RETRY,
  which the core asks again.
- **A clients file that can't be read for a passing reason** while the store runs
  is read again after a delay. The RESTORE or PUBLISH held for it stays held.
  Damage, or a file that isn't there, still fails as today.
- **SNAPSHOT_SYNC may complete RETRY**: the snapshot isn't on media and will not
  be; take it again. After a failed fsync the bytes written before it are lost
  for good, so syncing once more proves nothing. The core drops the image. A
  capture is made again after `retry_ns`; an adoption ends as one whose FETCH
  failed. Every other failure of it still fences.
- **The DROP of a lost image goes out at once**, before the delay of the next
  capture, since a full disk may have no room for two images. The epoch guard
  doesn't hold it, as it holds the DROP of every other image: the handoff that
  lifts the guard may be waiting for a new fetch of that very snapshot.
- **The library carries that DROP out at once too**, in both modes. The DROP
  names the safe store revision, and in replicated mode the library holds a
  DROP until that revision is on media, because a crash could bring back an
  older one that names the snapshot. No revision ever needed a lost image that
  this run captured or transferred, so nothing is waited for: otherwise the
  image keeps its space for as long as the store's own writes fail, perhaps for
  want of that space. A file that a FETCH found already here keeps the wait.
- The library's half of a SNAPSHOT_SYNC reports RETRY for a passing reason, for
  the clients file, its rename and the directory. The application may report it
  for its own half.
- Room for a checkpoint on a full disk is the operator's: the snapshot's files
  need space outside the log. The replica waits and says so: `waiting` names the
  errno of a library's snapshot file that failed for a passing reason, after the
  reads' in the order of section 2.7, until one of its kind succeeds.
