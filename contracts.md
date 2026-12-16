# Contracts between the changes of "Every crashed node can start again"

Binding while the goal runs. The lasting design is in the repository:
`docs/design/io/store-open.md` and the decisions it cites.

## 1. Directory listing (`include/vsr-io.h`)

`VSR_IO_SQE_GETDENTS` is the last `enum vsr_io_sqe_opcode`, after
`VSR_IO_SQE_PROVIDE`. Semantics: `docs/design/io/uring.md`, "The executor
contract", row GETDENTS; why: `decisions/directory-listing`.

```c
VSR_IO_SQE_GETDENTS /* fd: dir; addr: path; addr2: buffer, aligned to 8;
                       length: its bytes; offset: 0, or the last entry's
                       position; result: bytes of vsr_io_dirent entries,
                       0 at the end */

/* One entry of a GETDENTS buffer, laid out as getdents64(2) writes it. The
 * next one starts `length` bytes after it. */
struct vsr_io_dirent {
    uint64_t inode;
    int64_t position; /* Where the entry after this one is read from. */
    uint16_t length;
    uint8_t type; /* DT_*, DT_UNKNOWN when the filesystem doesn't say. */
    char name[];  /* NUL-terminated. */
};
```

## 2. The refused start (`include/vsr.h`, `src/`)

`VSR_IO_REFUSED` is the last `enum vsr_io_status`, after `VSR_IO_CANCELLED`:
"The store doesn't fit the options. RECOVERY load only."

- `completion_failure` (`src/core.c`) latches `VSR_FAILURE_IDENTITY` for it, in
  every start mode.
- On any other operation it counts as `VSR_IO_FAILED`. Nothing in the library
  completes one with it.
- The wire doesn't carry it: the END frame and `vsr_io_streams_close` still
  take `VSR_IO_OK` to `VSR_IO_CANCELLED` only, and the comments that say "an
  enum vsr_io_status" there say so.

`vsr_io_store_open` takes one more argument, the identity the options name:

```c
void vsr_io_store_open(struct vsr_io_store *store, uint32_t start_mode,
                       const struct vsr_store_identity *expected,
                       uint64_t load_op, const struct vsr_store_read *read);
```

`vsr_io_store_base_resume(store, VSR_IO_REFUSED)` ends a recovery as a
refusal. For a held transaction the store takes it as `VSR_IO_FAILED`.

## 3. What an open says (`include/vsr-io.h`)

```c
/* Why a start was refused (docs/design/io/store-open.md, "Refusals"). */
enum vsr_io_store_refusal {
    VSR_IO_STORE_NOT_REFUSED,
    VSR_IO_STORE_REFUSED_USED, /* NEW or JOIN over the files of a store. */
    VSR_IO_STORE_REFUSED_FORMAT,
    VSR_IO_STORE_REFUSED_CLUSTER,
    VSR_IO_STORE_REFUSED_REPLICA,
    VSR_IO_STORE_REFUSED_DURABILITY,
    VSR_IO_STORE_REFUSED_BLOCK_BYTES,
    VSR_IO_STORE_REFUSED_SEGMENT_BYTES,
    VSR_IO_STORE_REFUSED_HEADER_BLOCKS, /* The core limits it comes from. */
    VSR_IO_STORE_REFUSED_MAX_SEGMENTS,
    VSR_IO_STORE_REFUSED_MAX_ENTRIES,
    VSR_IO_STORE_REFUSED_MAX_CLIENTS,
    VSR_IO_STORE_REFUSED_LIMITS /* Another limit of the core options. */
};

/* What a start found damaged (store-open.md, "Damage"). */
enum vsr_io_store_damage {
    VSR_IO_STORE_NOT_DAMAGED,
    VSR_IO_STORE_DAMAGED_LOG, /* Or missing, with clients files left. */
    VSR_IO_STORE_DAMAGED_CLIENTS,
    VSR_IO_STORE_DAMAGED_IMAGE /* As the application said. */
};

#define VSR_IO_STORE_ASIDE 8u
```

`struct vsr_io_store_status` gains, after `error`:

```c
    uint32_t refused; /* enum vsr_io_store_refusal */
    uint32_t damaged; /* enum vsr_io_store_damage */
    int32_t waiting;  /* errno the open waits for, positive, or zero. */
    uint32_t aside_files; /* Files set aside that the directory holds. */
    uint64_t aside[VSR_IO_STORE_ASIDE]; /* Their first distinct suffixes,
                                           then zeros. */
```

The superblock's fields are compared in the order format, cluster, replica,
durability, `block_bytes`, `segment_bytes`, `header_blocks`, slots. The change
that first needs a field or an enum adds it. The fields come in the order
above, whichever change lands first, and a reader prints a suffix as 16
lowercase hexadecimal digits.

`waiting` is positive (`ENOSPC`), while `error` beside it is negative. It also
holds the read's error, or `EIO` for a short count, while an unreadable range
is read again. It stays until the operation that failed succeeds: in a
creation that starts over, the records before that one leave it as it is.

`struct vsr_io_store` has `uint32_t open_changed`, set whenever one of these
five fields changes. The replica's poll turns it into a STATUS op and clears
it. The change with the waits adds it; the others set it.

## 4. The class of a failed operation (`src/io/store.h`)

```c
enum vsr_io_store_fault {
    VSR_IO_STORE_FAULT_SHORTAGE, /* ENOMEM, EAGAIN, EMFILE, ENFILE */
    VSR_IO_STORE_FAULT_ROOM,     /* ENOSPC, EDQUOT */
    VSR_IO_STORE_FAULT_RANGE,    /* EIO, ENODATA, EILSEQ, EBADMSG, EUCLEAN */
    VSR_IO_STORE_FAULT_ERROR     /* anything else */
};
enum vsr_io_store_fault vsr_io_store_fault(int32_t result);
```

`result` is the negative errno of a record. The store and the snapshot module
both use it, by the table of `store-open.md` "Shortages and errors".
`vsr_io_store_base_resume(store, VSR_IO_RETRY)` makes a recovery want the file
again after the store's delay. For a held transaction the module reports a
shortage as `VSR_IO_FAILED`, as before.

## 5. The path of damage (`src/io/store.c`)

Every verdict of damage goes through one private function,
`recovery_damaged(store, enum vsr_io_store_damage)`: it ends the load `CORRUPT`
under NEW and JOIN, and starts "Setting a log aside" under RECOVER. The change
that installs the image early calls it with `VSR_IO_STORE_DAMAGED_IMAGE`,
which nothing sets before. It expects the state RECOVERING and no record out.

## 6. The directory pass (`src/io/store.c`)

There is one pass, `struct vsr_io_listing` in `src/io/store.h`:
`listing_start`, `prepare_listing`, `listing_clients` (the next clients file;
it counts the files set aside on the way) and `listing_publish`, which gives
the status the count and the suffixes of a whole pass. The change that removes
strays uses it in every open that doesn't list yet, so `aside_files` and
`aside` are right after any start that went as far as its listing.
