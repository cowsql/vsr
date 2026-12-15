# Goal 1 contracts: fixed descriptor shapes

Binding while goal 1 runs. The design is
`docs/design/draft/fixed-shapes-counted-units.md`, "Decisions" and "Goal 1:
fixed descriptor shapes"; this file only fixes the names the changes share.

## Caps (`include/vsr.h`)

```c
#define VSR_MAX_MEMBERS 16u /* members per membership */
#define VSR_MAX_SPANS 8u    /* spans per blob, every blob kind */
```

Next to `VSR_MAX_STORE_CHANGES`. `struct vsr_limits` has no `members` and no
`spans_per_blob`. Every count check that read those fields reads the cap,
with the same result code it returned before (validation keeps its code; the
codec decoders keep their failure; `vsr_client_begin` and
`vsr_client_layout` return `VSR_EINVAL`). In the client, a seed, a learned
membership or an image above the client's own `members` capacity stays
`VSR_ELIMIT`. A reply whose membership is above `VSR_MAX_MEMBERS` is
malformed, `VSR_EINVAL`: no replica can hold one.

The reasons are in `docs/design/decisions/member-and-span-caps.md` and
`docs/design/decisions/fixed-descriptor-records.md`, written ahead of the
code.

## Storage records (`src/shapes.h`)

Internal header, includes only `vsr.h` and what that and `size_t` need. Types,
`_Static_assert`s and two size functions, below: a module that needs a copy
helper keeps it as a `static` function of its own.

```c
/* Bytes of an array of count members; count <= VSR_MAX_MEMBERS, so the
 * product can't overflow. */
static inline size_t vsr_shape_members_size(uint32_t count);
/* Bytes of an array of count spans; count <= VSR_MAX_SPANS, so the product
 * can't overflow. Added by task 101. */
static inline size_t vsr_shape_spans_size(uint32_t count);
```

They are the one place in `src/` outside `src/io/wire.h` that multiplies by
the size of a member or a span. Code that copies, or checks for overlap, or places an array
at its actual count calls it. Task 96 adds it and uses it in
`src/client/client.c`; 98 uses it in `src/core.c`, 99 in `src/epochs.c`, 100
in `src/io/replica.c`.

```c
struct vsr_shape_membership {
    struct vsr_membership membership;            /* .members -> members */
    struct vsr_member members[VSR_MAX_MEMBERS];
};

struct vsr_shape_epoch {
    struct vsr_epoch epoch;                      /* .current, .previous -> below */
    struct vsr_shape_membership current;
    struct vsr_shape_membership previous;
};

struct vsr_shape_blob {
    struct vsr_blob blob;                        /* .spans -> spans */
    struct vsr_span spans[VSR_MAX_SPANS];
};

struct vsr_shape_checkpoint {
    struct vsr_checkpoint checkpoint;            /* .epoch -> epoch.epoch */
    struct vsr_shape_epoch epoch;                /* .manifest.spans -> manifest */
    struct vsr_span manifest[VSR_MAX_SPANS];
};

struct vsr_shape_entry {
    struct vsr_entry entry;                      /* .body -> one member of body */
    union {
        struct vsr_shape_blob command;           /* VSR_REQUEST_COMMAND */
        struct vsr_shape_membership configuration; /* VSR_REQUEST_RECONFIGURE */
        struct vsr_check_epoch check;            /* VSR_REQUEST_CHECK_EPOCH */
    } body;
};

struct vsr_shape_client {
    struct vsr_client_record record;             /* .result.data.spans -> spans */
    struct vsr_span spans[VSR_MAX_SPANS];
};
```

The public struct is always the first member, so a record's address is its
public struct's address. On LP64, `sizeof(struct vsr_shape_entry)` is 344 and
`sizeof(struct vsr_shape_client)` is 192 (the draft's 536 per batch entry).

`struct vsr_shape_operation`, the operation root (draft step 2, last bullet),
also lives in `src/shapes.h`. Only `src/owned.c` and `src/core.c` read it; the
change that builds the copy defines it. The per-operation metadata stride is
`sizeof(struct vsr_shape_operation) + batch_entries x
(sizeof(struct vsr_shape_entry) + sizeof(struct vsr_shape_client))`, aligned
to the arena alignment.

As built by task 98: behind the root the slab holds `batch_entries`
`struct vsr_entry`, then their bodies, then `batch_entries`
`struct vsr_client_record`, then their spans. Consumers index the public
arrays, so an entry or client record can't be an array element there; the
records still give the sizes, and `_Static_assert`s pin the split. A refused
`vsr_operation_copy` leaves `output.data` alone but may have written the
slab, so an operation takes one copy. Both are intended, and
`src/shapes.h`, `src/internal.h` and `docs/design/core/overview.md` say so.

The parameter named `metadata_size` in `src/io/store.c` and `store.h` is the
size of a store's metadata region. It is not the function the draft removes
from `src/core.c`, and it stays.

## Wire maxima (`src/io/wire.h`)

Constants derived from the caps and the wire structs, each checked by a
`_Static_assert`; the change that rewrites `src/io/codec.c`'s maxima names
them with the `VSR_IO_WIRE_` prefix. Only `src/io/` reads them.

As built by task 100: `vsr_io_wire_members_size(count)`, also in
`src/io/wire.h`, is the wire twin of `vsr_shape_members_size`, for a
membership at its actual count. Its multiplication is allowed, like those of
the constants.

## Arena figures

The figures before were taken with `make benchmark` (a `--disable-sanitize`
build) before the first edit of task 96, the change that removes the member
and span limits. Task 101's spec holds them, row by row, and nobody measures
them again. Task 101 recorded the figures after, beside those before, in its
report. No file of the repository holds them:
`AGENTS.md` keeps history out of it.
