# Opening a store

Covers: nothing; [store.md](store.md) covers the store's files and links this doc.
Contract: `include/vsr-io.h`; `docs/vsr-api.md` "Indexed storage"; `docs/protocol.md` "Restart and persistence"
Tests: `tests/unit/store.c`, `tests/unit/snapshot.c`, `tests/unit/engine.c`, `tests/integration/snapshots.c`, `tests/integration/crash_points.c`, `tests/integration/restart.c`, `tests/fuzzy/recovery.c`

## Purpose

A replica that crashed can start again whatever became of its files. One
whose log is whole but full can't yet ("Known limits"). This doc says what
the store does with the directory it finds at a start:

- which log it recovers, which it refuses, and which it takes for lost;
- how it sets a damaged log aside and starts empty;
- what it does when the system is short of memory, descriptors or room;
- which files it removes, and which it never touches.

The scan that recovers a log, and the bytes it reads, are in
[store-format.md](store-format.md).

An open ends in one of four ways:

| End | Reason | RECOVERY load |
| --- | --- | --- |
| Recovered | the log is whole | `OK` with its row, or `NOT_FOUND` when it has no record |
| Created | there is no log, or it was set aside | `NOT_FOUND` |
| Refused | the log was written under other options, or the start mode forbids what is there | `REFUSED`, which fails the replica with `VSR_FAILURE_IDENTITY` |
| Failed | a damaged log under NEW or JOIN, or an error that is neither damage nor a shortage | `CORRUPT` or `FAILED`, which fail it with `VSR_FAILURE_STORAGE` |

## Invariants

1. **A refused start changes nothing.** It writes, renames and unlinks no
   file, so a start under the old options finds what it left.
2. **Only RECOVER sets a log aside**, and only before the RECOVERY load
   completes. Once the core has heard of a log, the store never swaps it for
   another.
3. **A file set aside is never written, renamed or unlinked again.** The
   library only counts and names them.
4. **Set aside before anything new.** The renames are on media before the
   core hears `NOT_FOUND` and before a new log is created. A crash in the
   middle leaves files that the next start sets aside in its turn.
5. **`NOT_FOUND` under RECOVER means a lost disk** to the core: neither a log
   with a record nor a clients file of an earlier one is left under a name
   the library reads. The one exception is a stray beside an empty log that
   could not be unlinked: no log names it, so nothing reads it.
6. **A shortage never ends an open.** It ends by success, by an error of
   another kind, or because the replica is stopping.

## How it works

### The order of an open

1. OPENAT of the directory, then of `log`.
2. No `log`: list the directory. Under RECOVER, set aside the clients files
   that an earlier log left. Under NEW and JOIN, refuse when the directory
   holds files of an earlier store ("Strays"). Then create the log
   ([store-format.md](store-format.md) "Creation").
3. A `log`: read its superblocks and judge them ("Refusals"), then scan it
   ([store-format.md](store-format.md) "Recovery").
4. The recovered state is judged: the verdicts of the scan, then the core's
   own check of a recovered row (`vsr_validate_recovered`). Under NEW and
   JOIN the scan ends with a refusal at the first record it takes, and a log
   without one is refused here when the directory holds files of an earlier
   store.
5. Under RECOVER, the application installs the recovered checkpoint ("The
   application's image").
6. The snapshot module loads the checkpoint's clients file.
7. The recovered prefix is made durable and the superblock of the new run is
   written.
8. Under RECOVER, list the directory and unlink the strays ("Strays").
9. FSYNC the directory. The store is READY and the RECOVERY load completes.
   Its row says how far the client table reaches, the clients file included
   (`clients_through`, decisions/replay-keeps-stored-results). A witness's
   says 0: what its table has is left from another role.

Damage found in steps 3 to 6 leads to "Setting a log aside" under RECOVER,
and to `CORRUPT` under NEW and JOIN. Nothing before step 7 writes to the
log, so a log set aside is as the open found it.

### Refusals

A log is refused when content whose checksum is good says it was written
under other options (decisions/wrong-options-refuse-the-start). The status
names the first difference found (`vsr_io_store_status.refused`).

- **The superblock.** Its 104 bytes and the place of its magic, format and
  CRC are the same in every format, so a superblock of another format is
  recognised and refused. The store reads the first 128 KiB of the file, or
  two blocks when they are more, and at most the file or the tail ring.
  - Copy A is at byte 0, whatever the block size. Copy B counts at the
    configured block size. When neither is valid, a copy counts at any power
    of two from 512 on that its own `block_bytes` names. So a changed block
    size is refused even when a crash tore copy A.
  - A copy is valid as [store-format.md](store-format.md) "Superblock"
    says, over its own block as far as it was read.
  - Refused: another `format`, `block_bytes`, `segment_bytes` or
    `header_blocks`; another cluster, replica or durability, once the
    superblock has an identity; a file, or a superblock, with more slots
    than `max_segments`.
- **The identity of the log.** While the superblock has none, the one in the
  start segment's header or the IDENTITY record must be the replica's.
- **The start mode.** NEW and JOIN say that the replica never ran. A log with
  a record, or the files of an earlier store ("Strays"), say that it did. So
  a damaged log is refused too when the scan takes a record before it meets
  the damage.
- **The limits.** Valid content that needs more than a configured limit is
  refused, never taken for damage:
  - the chain's next record, when its header has a good CRC and a length
    above the record limit;
  - a segment header, a record's change or the recovered row that decodes
    except for a limit of the core (`VSR_ELIMIT`), and a command or a result
    longer than its limit. The header left in a freed slot doesn't count;
  - more ops than `max_entries`, or more clients than `max_clients`, in the
    log or with the clients file. The log has to fit after each record that
    the scan replays, not only after the last;
  - a clients file whose header counts more than `max_clients`, or with a
    record longer than `result_bytes`. Only the CRC after such a record
    vouches for its length, so the reader goes on to it, over as many slabs
    as it takes: a good one is a refusal, a bad one is damage.

A record above the limit that isn't the chain's next raises the floor F by
its header, whose CRC covers `flushed`, and the sweep goes on behind the
header.

A refusal comes before damage as far as the open has read. An unreadable
range, or valid bytes that contradict the log, end the scan where they are,
and what lies behind them refuses nothing. Such a log is damaged under the
old options too.

### Damage

Everything else that keeps a log from being recovered whole is damage
(decisions/damage-is-a-lost-disk):

- no valid superblock, or one with a zero `start_segment`, `generation` or
  `slots`;
- a file shorter than its superblock names, or a `start_slot` outside it;
- a start slot without the start segment's header;
- a chain that ends below F, or an op of the log that the scan did not
  replay (decisions/durable-floor);
- valid bytes that contradict the log: a change that `index_apply` refuses,
  records without an identity or a hard state, an identity that the
  superblock contradicts, or a row that fails the core's check;
- a missing or damaged clients file of the recovered checkpoint, one that
  names another snapshot or cluster included;
- an application image that the application finds missing or damaged;
- a range of any of these files that cannot be read ("Shortages and
  errors").

A bad record above F is the expected torn tail of a crash, not damage.

### Setting a log aside

Damage under RECOVER:

1. The store draws a random nonzero 64-bit suffix, written as 16 lowercase
   hexadecimal digits.
2. It lists the directory and renames every `clients-<id>` to
   `clients-<id>.<suffix>`. It repeats the listing until a whole pass finds
   none.
3. It closes `log` and renames it to `log.<suffix>`.
4. It FSYNCs the directory.
5. It forgets everything it read, completes the RECOVERY load `NOT_FOUND`
   and creates a new log.

A name says what a file is: the library reads, writes and unlinks only
`log`, `log.tmp`, `clients-<id>` and `clients-<id>.tmp`, with an id of 32
lowercase hexadecimal digits. So a file set aside is out of its reach, and
two logs set aside never share a name. Without a `log` the same steps run
but for the third, and only when there is a clients file.

The core then does what it does after a lost disk: it owes a quorum
recovery, in both durability modes, and takes no part until that is done
(`docs/protocol.md` "Restart and persistence"). A group of one has no peer to
recover from, so it stays up in RECOVERING, and its data in the files set
aside.

`vsr_io_store_status` says what this start found damaged (`damaged`), how
many files the directory holds that were set aside, by this start or earlier
ones (`aside_files`), and their first suffixes (`aside`). The operator
removes them, or keeps them to look at.

### Shortages and errors

Every file operation of an open, the snapshot module's included, is judged
by one rule in every start mode (decisions/an-open-waits-for-resources):

| Result | Class | The open |
| --- | --- | --- |
| An errno of the engine's shortage list (decisions/errno-classes), or no free file slot of the engine | shortage | makes the same operation again, without limit |
| `ENOSPC`, `EDQUOT` | no room | the same |
| `EIO`, `ENODATA`, `EILSEQ`, `EBADMSG`, `EUCLEAN` or a short count, from a read inside the file | unreadable range | reads the same range 4 times in all; then it is damage |
| anything else | error | fails ("Failure handling"); the unlink of a stray is given up instead |

- Until its RENAMEAT, a creation that meets a shortage or finds no room starts
  again at its OPENAT of `log.tmp`, which empties the file: so no block is
  written twice (decisions/blocks-never-rewritten).
- An operation is made again after 10 ms, and then after twice as long each
  time, up to 1 s. Its success starts the delays over. In a creation that
  started again, the success of a record before the one that failed does not.
  Nor does that of the creation's own listing of the directory, even when the
  listing is what failed: the OPENAT after it ends that wait.
- An unreadable range is damage wherever it lies in the log, free slots
  included: it can hide an acknowledged sequence, so the floor F is not
  known.
- Bytes that were read whole but fail their checks are another matter. The
  scan reads a bad record a second time and then judges it by F
  ([store-format.md](store-format.md) "Recovery"). The superblocks, a
  segment's header and the clients file are judged at once.
- From its failure until it succeeds, `waiting` in the status holds the
  operation's errno as a positive number: `ENFILE` when the engine has no
  free file slot (for the directory and the log, only while a detached
  replica's are still being cleared: engine.md, "Engine file slots"), and
  the read's own error, or `EIO` for a short count, while
  an unreadable range is read again. A replica that waits for room therefore
  says so, and names the files set aside, whose removal may give the room.
- A superblock write of a recovery is made again into the same copy, so the
  other one stays whole.
- A replica that is stopping doesn't wait: the next wait ends the open with
  `CANCELLED`, so that held STOREs complete (`FAILED`) and the detach can go
  on.

The store arms its waits on the replica's FLUSH deadline handle, which it
uses for nothing else before it is READY.

### The application's image

The application holds a half of the recovered checkpoint that only it can
judge. Its `SNAPSHOT_INSTALL` tells (decisions/image-installed-before-the-row).

Under RECOVER, when the recovered row names a checkpoint, the role is FULL
and the hard state isn't RETIRED, the engine forwards a `SNAPSHOT_INSTALL` of
it before it answers the RECOVERY load. The task is the one the core issues
first for such a row: the checkpoint and its op, the row's sequence, peer 0.

- `OK`: the open goes on. When the core then issues its own INSTALL of that
  checkpoint, the engine completes it `OK` without the application, which
  has seen nothing in between. This holds for the first INSTALL or APPLY of
  the run only.
- `CORRUPT` or `NOT_FOUND`: the image is damaged or missing, and the log is
  set aside. A log without its image is of no use: the entries before the
  checkpoint are trimmed.
- Any other status isn't about the image. The row is delivered, and the
  engine completes the core's INSTALL with that status, which fences the
  replica with `VSR_FAILURE_APPLICATION`.

After the log is set aside, a replica that recovers from its peers gets an
INSTALL from the core before any APPLY, of no checkpoint (reset to genesis) or
of one it fetched. A group of one gets neither, since it stays in RECOVERING.
The snapshot's id may be the same as the damaged image's. So an application that answered `CORRUPT` or
`NOT_FOUND` must not count that image as one it holds: a later FETCH of the
id has to bring it whole. The library issues no DROP for the images of a log
set aside.

### Strays

A clients file that no recovered checkpoint names is a stray: a CAPTURE whose
record never committed, a DROP that a crash undid, or the rest of an earlier
store (decisions/stray-store-files).

- **RECOVER of a whole log** unlinks, once the recovered prefix is durable
  and before the store is READY, every `clients-<id>` that the recovered
  checkpoint doesn't name and every `clients-<id>.tmp`. A WITNESS needs none.
  An unlink that fails of no shortage is ignored: the next start tries again.
- **RECOVER without a log** sets the clients files aside: the log that named
  them was lost, and nobody judged them.
- **NEW and JOIN** are refused when the directory has a `clients-<id>` or a
  file set aside, even without a log or with one that has no record. A
  replica ran there, and one that ran starts with RECOVER. So NEW is refused
  over an empty log when a checkpoint's clients file outlived the log's
  records, until a RECOVER has unlinked the file. A `clients-<id>.tmp` or a
  `log.tmp` alone refuses nothing.

### Listing the directory

A listing is a run of `GETDENTS` records (decisions/directory-listing) into
the tail ring, which is scratch until the store is READY or creates a log. A
pass that renamed or unlinked a file is followed by another one from position
0, until one changes nothing. Every listing also counts the files set aside
and keeps the first 8 suffixes. A creation lists the directory each time it
starts over, so the status follows an operator who makes room.

## Edges

- **[store-format.md](store-format.md)** has the bytes, the creation and
  the scan; [store.md](store.md) has the store once it is READY.
- **The core** hears only the RECOVERY load's end. `REFUSED` maps to
  `VSR_FAILURE_IDENTITY`; `NOT_FOUND` is the lost disk it already handles
  (decisions/recover-missing-log).
- **The snapshot module** ([snapshot.md](snapshot.md)) reads the recovered
  checkpoint's clients file. It reports a shortage as `RETRY`, and the store
  asks again after the delay; an unreadable range it tries itself, over the
  store's wait (`vsr_io_store_wait`). It serves
  no stream before the store is READY, so no peer reads a file that is about
  to be set aside.
- **The loop** ([engine.md](engine.md)) forwards the early INSTALL and takes
  its completion, polls the store's waits, and emits a STATUS op when
  `refused`, `damaged`, `waiting` or the files set aside change.
- **The application** executes the INSTALL, and removes the files set aside.
  Another adapter of the core can keep the same promise: install the
  recovered checkpoint before it completes the RECOVERY load, and answer
  `NOT_FOUND` when the image is gone.

## Failure handling

- **A crash at any record** of an open is followed by a start that finishes
  what the first began: a log still under its name is judged again, a clients
  file left without its log is set aside, and a log whose clients files are
  set aside already is damaged by that and follows them, under another
  suffix.
- **An error that is neither damage nor a shortage**, such as `EACCES` or
  `EROFS`, fails the replica with `VSR_FAILURE_STORAGE`. Nothing has moved
  then, and the next start finds the same files, but for the strays unlinked
  so far, unless it comes while a log is being set aside: the files renamed
  so far keep their new names, and the next start goes on as after a crash
  there.
- **A failed write or flush** of step 7 or of a creation, other than a
  shortage or a lack of room, fails the same way.
- **Damage found once the store is READY**, by a LOAD or by the application,
  fences the replica. The next start finds it again and sets the log aside.

## Tests

- `tests/unit/store.c` covers each refusal and each kind of damage over its
  disk model, each class of error at each record of an open, the delays, a
  stop during a wait, a crash at each record of setting a log aside, with the
  new names kept, lost or kept in part, and a crash at each record of an open
  that unlinks strays.
- `tests/unit/snapshot.c` covers the clients file's refusals, damage and
  retries.
- `tests/unit/engine.c` covers the application's image (`test_image_*`):
  who gets the early INSTALL, each answer to it, and a stop while it is out.
- `tests/integration/snapshots.c` restarts a member of three whose image is
  lost or damaged (`test_image_fault`), and crashes a replica in a CAPTURE
  and has the checkpoint before it fetched from what the next start leaves.
- `tests/integration/crash_points.c` crashes a member of three at each record
  of an open, and at each completion, until the store is READY: over a
  damaged log, a damaged clients file and a damaged image
  (`test_damaged_*`), and over a whole log with strays (`test_strays`). The
  names that no FSYNC covered are lost in one run and kept in another. The
  next start brings the member to NORMAL, with every byte of what it set
  aside still in the directory, or without the strays. It sends no vote before
  its peers answered the quorum recovery it owes.
- `tests/integration/restart.c` damages or removes each kind of file of a
  member of three, twice in a row, and compares every file set aside with
  what the crash left. It also starts a member under each changed option, a
  group of one with a damaged log, a member whose disk has no room for a
  second log, one whose donor refuses its fetches for a while, one ten times in
  a row with nothing new in its log, and two members of five at once.
- `tests/fuzzy/recovery.c` compares the verdict on a damaged image with an
  independent reading of it.

## Known limits

- A replica whose log is whole but full, with nothing to free and a tail it
  can't move, fails at each start. Its records fill so only with views its
  group went to while it couldn't read (store-format.md "Known limits").
- The residual of decisions/durable-floor: damage of the last flushed records
  before their floor is on media reads as a torn tail. The log is then kept
  in use without them, not set aside, and a clients file that only they
  named is unlinked as a stray.
- With `direct_io` 0, a recovery can take for durable what only the page
  cache holds, after a writeback that failed
  (open/store-buffered-recovery-trusts-page-cache).
- A block size above 64 KiB that was changed is recognised by copy A only.
- A directory listing blocks the engine's loop while the kernel reads it
  (decisions/directory-listing).
- The files set aside keep their full size until somebody removes them.
