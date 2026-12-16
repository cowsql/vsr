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
when an operation of its kind succeeds. The delay counts from the first poll
after the failure, like the wait of an open.

### 2.2 A failed write

- It goes out again after the delay: the same ring bytes to the same blocks.
- Never while the first try is still out: an operation is tried again only once
  its completion arrived.
- While the write path waits, the store issues no other write, superblock or
  flush. Writes already out complete normally. After the delay the failed ones
  go first, then the rest in order.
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
- a queued or running load that reads from the slot.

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

### 2.8 Stop

A replica that stops doesn't sit out a delay. The store tries each failed
operation once more at once. If that fails too, the store fails: every held op
completes FAILED and the detach can end. An operation the kernel never completes
(a hung disk) still holds the detach, as today.
