#ifndef VSR_INTERNAL_H
#define VSR_INTERNAL_H

#include "vsr.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define VSR_INDEX_NONE UINT32_MAX

/* Hot descriptors are separate from operation-owned cold metadata storage. */
enum vsr_slot_state {
    VSR_SLOT_FREE,
    VSR_SLOT_BUILDING,
    VSR_SLOT_READY,
    VSR_SLOT_ACTIVE
};

struct vsr_operation {
    struct vsr_op output;
    uint64_t generation;
    uint64_t reserved_bytes;
    uint64_t tag;          /* Protocol-owned completion discriminator. */
    unsigned char *memory; /* The slab: struct vsr_shape_operation, then
                              batch records; see src/shapes.h. */
    uint32_t *leases;
    uint64_t emitted; /* LOAD: now when published, in the list of LOADs. */
    uint32_t load_prev;
    uint32_t load_next;
    uint32_t batch_entries; /* Entry and client records in the slab. */
    uint32_t lease_count;
    uint32_t lease_capacity;
    uint32_t index;
    uint32_t next;
    uint32_t state;
    bool reserves_lease;
    bool loading; /* A published LOAD in the list of LOADs. */
};

struct vsr_lease {
    uint64_t id;
    uint64_t bytes;
    uint32_t references;
    uint32_t next;
    uint32_t hash_next;
    bool releasing;
};

/* The installed history seen by callers while a foreign base is rebuilt. */
struct vsr_history_status {
    uint64_t committed;
    uint64_t applied;
    uint64_t survived;
    uint32_t restart;
    bool frozen;
};

struct vsr {
    struct vsr_options options; /* seed points into this arena. */
    struct vsr_status status; /* Protocol owns configuration/progress fields. */
    struct vsr_history_status previous_history;
    void *protocol;
    size_t arena_size;
    struct vsr_operation *operations;
    struct vsr_lease *leases;
    uint32_t *lease_buckets;
    uint64_t now;
    uint64_t origin; /* The first TIME: what came before it dates from it. */
    uint64_t payload_bytes;
    uint64_t reserved_bytes;
    uint64_t progress_bytes;
    uint32_t operation_free;
    uint32_t operation_free_count;
    uint32_t operation_ready_first;
    uint32_t operation_ready_last;
    uint32_t lease_free;
    uint32_t lease_free_count;
    uint32_t release_first;
    uint32_t release_last;
    uint32_t reserved_leases;
    /* Published LOADs not yet completed, oldest first: in publication order,
     * so in the order of their stamps. */
    uint32_t load_first;
    uint32_t load_last;
    bool time_set;
    bool initialized;
    bool stopping;
    bool protocol_quiesced;
    bool state_changed;
    /* A blocked input asked for a readable cache pin to be released; the
     * release waits until the protocol poll is idle. */
    bool relief_pending;
};

/* Protocol-private arena is laid out with checked arithmetic; no allocation. */
int vsr_protocol_size(const struct vsr_options *options, size_t *size,
                      size_t *alignment);
void vsr_protocol_init(struct vsr *v, void *memory, size_t size);
/* event returns AGAIN only before retaining/mutating the submitted input. */
int vsr_protocol_event(struct vsr *v, const struct vsr_event *event,
                       uint32_t lease);
/* The completed operation and completion lease remain alive during this call.
 * Completion cannot refuse admission: record intent, then issue work in poll. */
void vsr_protocol_complete(struct vsr *v, struct vsr_operation *operation,
                           const struct vsr_event *event, uint32_t lease);
/* Perform at most one bounded transition; true means a transition was made. */
bool vsr_protocol_poll(struct vsr *v);
/* Release one reconstructible cache pin after an input's resource admission
 * failed. The unconsumed input remains entirely caller-owned. */
bool vsr_protocol_relieve_pressure(struct vsr *v);
uint64_t vsr_protocol_deadline(const struct vsr *v);
/* Bring status.waiting up to date (src/protocol.h vsr_protocol_aside). The
 * runtime calls it after every admitted event and every poll, so the flags are
 * current at each poll. */
void vsr_protocol_waiting(struct vsr *v);
/* Publish the restart number and surviving position of the local history. */
void vsr_protocol_history_status(struct vsr *v);
/* Release every protocol-owned lease/reference. Already issued effects drain. */
void vsr_protocol_stop(struct vsr *v);

/* Operation construction is private until publish. Each successful acquire must
 * be followed by publish or abort. completion_bytes reserves the maximum total
 * blob bytes a successful completion can return, not bytes in the output graph.
 * LOAD/APPLY/CAPTURE/FETCH also reserve one input lease, even with zero bytes. */
struct vsr_operation *vsr_operation_acquire(struct vsr *v, uint32_t type,
                                            uint64_t arg, uint64_t tag,
                                            uint64_t completion_bytes);
/* Whether acquire would act on this operation now: hand out a slot, or fail the
 * instance because its IDs ran out. Takes no slot and changes nothing. A
 * deadline asks it, so that a timer whose action would be refused is not
 * reported (docs/design/decisions/deadline-means-work.md). */
bool vsr_operation_available(const struct vsr *v, uint32_t type,
                             uint64_t completion_bytes);
/* Copy descriptor graphs/spans only, into the operation's slab of fixed
 * records; all payload bytes remain referenced. The caller holds every input
 * lease backing those bytes using hold below. A copy never fails for lack of
 * space; it refuses with ELIMIT a graph that no record can hold: a count above
 * VSR_MAX_MEMBERS, VSR_MAX_SPANS, VSR_MAX_STORE_CHANGES or batch_entries, an
 * unknown shape, or a STORE that repeats a change type (PUBLISH and RESTORE
 * count as one, as internal STORE builders use each at most once). A refused
 * copy leaves output.data as it was; the slab's contents are then
 * unspecified, so an operation takes one copy. */
int vsr_operation_copy(struct vsr_operation *operation, const void *data);
bool vsr_operation_hold(struct vsr *v, struct vsr_operation *operation,
                        uint32_t lease);
void vsr_operation_publish(struct vsr *v, struct vsr_operation *operation);
void vsr_operation_abort(struct vsr *v, struct vsr_operation *operation);
struct vsr_operation *vsr_operation_find(struct vsr *v, uint64_t id);
/* The id of the most recently published operation, or zero when none is
 * queued: modules record it to match a completion to the intent it serves. */
uint64_t vsr_operation_last_id(const struct vsr *v);
/* When the oldest LOAD still outstanding was published, VSR_NO_DEADLINE when
 * none is: constant time, from the list of LOADs. */
uint64_t vsr_operation_oldest_load(const struct vsr *v);

/* Event callbacks borrow one reference. Retain anything needed after return.
 * Index NONE represents an event with no data and retain/release are no-ops.
 * Retaining never fails for lack of capacity: a false result means the lease
 * is not live, is queued for release, or its reference count would overflow,
 * an invariant failure that has already latched and quiesced the protocol
 * (the state stays STOPPING once a STOP was admitted). Callers
 * unwind without recording the lease; nothing is retried or lost, because
 * no further work is admitted or issued after a failure. */
bool vsr_lease_retain(struct vsr *v, uint32_t lease);
void vsr_lease_release(struct vsr *v, uint32_t lease);

/* First fatal failure wins. Polling/protocol admission stops; effects and leases
 * can still be drained. stop releases protocol-held references exactly once. */
void vsr_fail(struct vsr *v, uint32_t code,
              const struct vsr_operation *operation, int32_t status);
void vsr_changed(struct vsr *v);
/* Checked absolute deadline; overflow fences with EXHAUSTED. */
uint64_t vsr_after(struct vsr *v, uint64_t delay);

#endif
