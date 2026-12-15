#ifndef VSR_SHAPES_H
#define VSR_SHAPES_H

/* Fixed storage records: each holds a public descriptor and the inline
 * arrays its pointers aim at, sized by VSR_MAX_MEMBERS and VSR_MAX_SPANS.
 * The public struct is always the first member, so a record's address is its
 * public struct's address. Types, static assertions and one function. */

#include "vsr.h"

#include <stddef.h>
#include <stdint.h>

/* Bytes of an array of count members; count <= VSR_MAX_MEMBERS, so the
 * product can't overflow. */
static inline size_t vsr_shape_members_size(uint32_t count)
{
    return (size_t)count * sizeof(struct vsr_member);
}

struct vsr_shape_membership {
    struct vsr_membership membership; /* .members -> members */
    struct vsr_member members[VSR_MAX_MEMBERS];
};

struct vsr_shape_epoch {
    struct vsr_epoch epoch; /* .current, .previous -> below */
    struct vsr_shape_membership current;
    struct vsr_shape_membership previous;
};

struct vsr_shape_blob {
    struct vsr_blob blob; /* .spans -> spans */
    struct vsr_span spans[VSR_MAX_SPANS];
};

struct vsr_shape_checkpoint {
    struct vsr_checkpoint checkpoint; /* .epoch -> epoch.epoch */
    struct vsr_shape_epoch epoch;     /* .manifest.spans -> manifest */
    struct vsr_span manifest[VSR_MAX_SPANS];
};

struct vsr_shape_entry {
    struct vsr_entry entry; /* .body -> one member of body */
    union {
        struct vsr_shape_blob command;             /* VSR_REQUEST_COMMAND */
        struct vsr_shape_membership configuration; /* VSR_REQUEST_RECONFIGURE */
        struct vsr_check_epoch check;              /* VSR_REQUEST_CHECK_EPOCH */
    } body;
};

struct vsr_shape_client {
    struct vsr_client_record record; /* .result.data.spans -> spans */
    struct vsr_span spans[VSR_MAX_SPANS];
};

#define VSR_SHAPE_ASSERT(test, what) _Static_assert(test, what)

/* The public struct leads, and the record is no more aligned than it. */
VSR_SHAPE_ASSERT(offsetof(struct vsr_shape_membership, membership) == 0 &&
                     _Alignof(struct vsr_shape_membership) ==
                         _Alignof(struct vsr_membership),
                 "membership record starts with and aligns as its struct");
VSR_SHAPE_ASSERT(offsetof(struct vsr_shape_epoch, epoch) == 0 &&
                     _Alignof(struct vsr_shape_epoch) ==
                         _Alignof(struct vsr_epoch),
                 "epoch record starts with and aligns as its struct");
VSR_SHAPE_ASSERT(offsetof(struct vsr_shape_blob, blob) == 0 &&
                     _Alignof(struct vsr_shape_blob) ==
                         _Alignof(struct vsr_blob),
                 "blob record starts with and aligns as its struct");
VSR_SHAPE_ASSERT(offsetof(struct vsr_shape_checkpoint, checkpoint) == 0 &&
                     _Alignof(struct vsr_shape_checkpoint) ==
                         _Alignof(struct vsr_checkpoint),
                 "checkpoint record starts with and aligns as its struct");
VSR_SHAPE_ASSERT(offsetof(struct vsr_shape_entry, entry) == 0 &&
                     _Alignof(struct vsr_shape_entry) ==
                         _Alignof(struct vsr_entry),
                 "entry record starts with and aligns as its struct");
VSR_SHAPE_ASSERT(offsetof(struct vsr_shape_client, record) == 0 &&
                     _Alignof(struct vsr_shape_client) ==
                         _Alignof(struct vsr_client_record),
                 "client record starts with and aligns as its struct");

/* Each inline array is aligned for its element type. */
VSR_SHAPE_ASSERT(offsetof(struct vsr_shape_membership, members) %
                         _Alignof(struct vsr_member) ==
                     0,
                 "members aligned");
VSR_SHAPE_ASSERT(offsetof(struct vsr_shape_blob, spans) %
                         _Alignof(struct vsr_span) ==
                     0,
                 "blob spans aligned");
VSR_SHAPE_ASSERT(offsetof(struct vsr_shape_checkpoint, manifest) %
                         _Alignof(struct vsr_span) ==
                     0,
                 "manifest spans aligned");
VSR_SHAPE_ASSERT(offsetof(struct vsr_shape_client, spans) %
                         _Alignof(struct vsr_span) ==
                     0,
                 "result spans aligned");

/* Each record is its parts and no more: a struct of pointer-aligned members
 * needs no padding. */
VSR_SHAPE_ASSERT(sizeof(struct vsr_shape_membership) ==
                     sizeof(struct vsr_membership) +
                         VSR_MAX_MEMBERS * sizeof(struct vsr_member),
                 "membership record size");
VSR_SHAPE_ASSERT(sizeof(struct vsr_shape_epoch) ==
                     sizeof(struct vsr_epoch) +
                         2 * sizeof(struct vsr_shape_membership),
                 "epoch record size");
VSR_SHAPE_ASSERT(sizeof(struct vsr_shape_blob) ==
                     sizeof(struct vsr_blob) +
                         VSR_MAX_SPANS * sizeof(struct vsr_span),
                 "blob record size");
VSR_SHAPE_ASSERT(sizeof(struct vsr_shape_checkpoint) ==
                     sizeof(struct vsr_checkpoint) +
                         sizeof(struct vsr_shape_epoch) +
                         VSR_MAX_SPANS * sizeof(struct vsr_span),
                 "checkpoint record size");
VSR_SHAPE_ASSERT(sizeof(struct vsr_shape_client) ==
                     sizeof(struct vsr_client_record) +
                         VSR_MAX_SPANS * sizeof(struct vsr_span),
                 "client record size");

#if UINTPTR_MAX == UINT64_MAX
/* LP64: 536 bytes of records per batch entry. */
VSR_SHAPE_ASSERT(sizeof(struct vsr_shape_entry) == 344, "entry is 344 bytes");
VSR_SHAPE_ASSERT(sizeof(struct vsr_shape_client) == 192, "client is 192 bytes");
#endif

#undef VSR_SHAPE_ASSERT

#endif /* VSR_SHAPES_H */
