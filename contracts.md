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
`_Static_assert`s and one function, below: a module that needs a copy helper
keeps it as a `static` function of its own.

```c
/* Bytes of an array of count members; count <= VSR_MAX_MEMBERS, so the
 * product can't overflow. */
static inline size_t vsr_shape_members_size(uint32_t count);
```

It is the one place in `src/` outside `src/io/wire.h` that multiplies by the
size of a member. Code that copies, or checks for overlap, or places an array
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
to the arena alignment: the root, then the entry records, then the client
records.

## Wire maxima (`src/io/wire.h`)

Constants derived from the caps and the wire structs, each checked by a
`_Static_assert`; the change that rewrites `src/io/codec.c`'s maxima names
them with the `VSR_IO_WIRE_` prefix. Only `src/io/` reads them.

## Arena figures

The figures before were taken with `make benchmark` (a `--disable-sanitize`
build) before the first edit of task 96, the change that removes the member
and span limits. Its spec holds them; it records the `arena_bytes` column per
row in its report and in its commit's body, and nobody measures them again. The last
change of the goal records the figures after, beside those before, in its
report and its commit's body. No file of the repository holds them:
`AGENTS.md` keeps history out of it.
