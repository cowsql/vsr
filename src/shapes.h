#ifndef VSR_SHAPES_H
#define VSR_SHAPES_H

/* Fixed storage records: each holds a public descriptor and the inline
 * arrays its pointers aim at, sized by VSR_MAX_MEMBERS and VSR_MAX_SPANS.
 * The public struct is always the first member, so a record's address is its
 * public struct's address. Types, static assertions and two functions. */

#include "vsr.h"

#include <stdalign.h>
#include <stddef.h>
#include <stdint.h>

/* Bytes of an array of count members; count <= VSR_MAX_MEMBERS, so the
 * product can't overflow. */
static inline size_t vsr_shape_members_size(uint32_t count)
{
    return (size_t)count * sizeof(struct vsr_member);
}

/* Bytes of an array of count spans; count <= VSR_MAX_SPANS, so the product
 * can't overflow. */
static inline size_t vsr_shape_spans_size(uint32_t count)
{
    return (size_t)count * sizeof(struct vsr_span);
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

/* What a log state aims at besides its entries. */
struct vsr_shape_log {
    struct vsr_shape_epoch epoch;           /* .epoch */
    struct vsr_shape_checkpoint checkpoint; /* .checkpoint */
};

/* The fixed part of an operation's data graph: the root of its slab. Exactly
 * one member is live, chosen by the operation's type (and a message's type).
 * Each public struct leads its member, and every pointer aims at an inline
 * record of the member or at the slab's batch records, below the root.
 * Read only by src/owned.c, which fills it, and src/core.c, which sizes it. */
struct vsr_shape_operation {
    union {
        struct {
            struct vsr_message message; /* .body -> one member of body */
            union {
                struct vsr_prepare prepare; /* .batch -> batch records */
                struct {
                    struct vsr_log_state state; /* START_VIEW */
                    struct vsr_shape_log log;
                } log;
                struct {
                    struct vsr_recovery recovery; /* .state -> state */
                    struct vsr_log_state state;
                    struct vsr_shape_log log;
                } recovery;
                struct vsr_fetch fetch;
                struct {
                    struct vsr_state_chunk chunk; /* .state -> log */
                    struct vsr_shape_log log;
                } chunk;
                struct {
                    struct vsr_restart_call call; /* .epoch -> epoch */
                    struct vsr_shape_epoch epoch;
                } restart_call;
                struct {
                    struct vsr_restart_answer answer; /* .state -> state */
                    struct vsr_log_state state;
                    struct vsr_shape_log log;
                } restart_answer;
                struct vsr_shape_epoch epoch;           /* START/NEW_EPOCH */
                struct vsr_shape_checkpoint checkpoint; /* CHECKPOINT */
                struct vsr_nonce nonce;
            } body;
        } send;
        struct {
            struct vsr_reply reply; /* .membership -> membership */
            struct vsr_shape_membership membership;
            struct vsr_span spans[VSR_MAX_SPANS]; /* .result.data.spans */
        } reply;
        struct {
            struct vsr_store store; /* .changes -> changes */
            struct vsr_change changes[VSR_MAX_STORE_CHANGES];
            /* Each change type at most once, PUBLISH and RESTORE as one. */
            struct vsr_hard_state hard; /* .epoch -> hard_epoch */
            struct vsr_shape_epoch hard_epoch;
            struct vsr_shape_checkpoint checkpoint;
            struct vsr_store_identity identity;
        } store;
        struct vsr_apply apply; /* .batch -> batch records */
        struct vsr_store_read read;
        struct vsr_read_fence fence;
        struct {
            struct vsr_snapshot_task task; /* .checkpoint, .basis -> below */
            struct vsr_shape_checkpoint checkpoint;
            struct vsr_shape_checkpoint basis;
        } snapshot;
    };
};

/* The slab behind the root holds one batch, as a batch has one array at a
 * time: batch_entries entries, then their bodies, then batch_entries client
 * records, then their result spans. A consumer indexes the public arrays,
 * struct vsr_entry and struct vsr_client_record, so each array is contiguous
 * and its inline storage follows it: sizeof(struct vsr_shape_entry) bytes
 * for an entry and its body, sizeof(struct vsr_shape_client) for a client
 * record and its spans. */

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

/* The root and the batch records tile the slab with no padding between: each
 * part starts aligned for the next, and no part is more aligned than the
 * arena's guaranteed alignment. */
VSR_SHAPE_ASSERT(
    sizeof(struct vsr_shape_operation) % _Alignof(struct vsr_shape_entry) ==
            0 &&
        sizeof(struct vsr_shape_entry) % _Alignof(struct vsr_client_record) ==
            0 &&
        sizeof(struct vsr_shape_client) % _Alignof(struct vsr_shape_entry) == 0,
    "slab parts are aligned");
VSR_SHAPE_ASSERT(_Alignof(struct vsr_shape_operation) <=
                         _Alignof(max_align_t) &&
                     _Alignof(struct vsr_shape_entry) <=
                         _Alignof(struct vsr_shape_operation) &&
                     _Alignof(struct vsr_shape_client) <=
                         _Alignof(struct vsr_shape_operation),
                 "operation root is the slab's strictest alignment");
VSR_SHAPE_ASSERT(offsetof(struct vsr_shape_entry, body) ==
                         sizeof(struct vsr_entry) &&
                     offsetof(struct vsr_shape_client, spans) ==
                         sizeof(struct vsr_client_record),
                 "a record is its public struct, then its inline storage");

#if UINTPTR_MAX == UINT64_MAX
/* LP64: 536 bytes of records per batch entry. */
VSR_SHAPE_ASSERT(sizeof(struct vsr_shape_entry) == 344, "entry is 344 bytes");
VSR_SHAPE_ASSERT(sizeof(struct vsr_shape_client) == 192, "client is 192 bytes");
#endif

#undef VSR_SHAPE_ASSERT

#endif /* VSR_SHAPES_H */
