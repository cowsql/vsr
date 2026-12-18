#ifndef VSR_READS_H
#define VSR_READS_H

#include "internal.h"

struct vsr_reads;

/* What a client route waits for before it answers LIMIT: a round that starts
 * after it asked, in the view and epoch it asked in. All zero before it asks. */
struct vsr_read_round {
    uint64_t number;
    uint64_t epoch;
    uint64_t view;
};

enum vsr_round_state {
    VSR_ROUND_NONE, /* Never asked for, or the view or epoch has changed. */
    VSR_ROUND_WAITING,
    VSR_ROUND_CONFIRMED
};

int vsr_reads_size(const struct vsr_options *options, size_t *size,
                   size_t *alignment);
void vsr_reads_init(struct vsr *v, void *memory, size_t size);
int vsr_reads_event(struct vsr *v, const struct vsr_event *event,
                    uint32_t lease, bool *handled);
bool vsr_reads_poll(struct vsr *v);
void vsr_reads_complete(struct vsr *v, struct vsr_operation *operation,
                        const struct vsr_event *event, uint32_t lease);
uint64_t vsr_reads_deadline(const struct vsr *v);
void vsr_reads_stop(struct vsr *v);
/* A new NORMAL installation inherits its entire current log. A subsequent
 * current-view committed entry establishes the prerequisite for read probes. */
void vsr_reads_normal(struct vsr *v);
/* Asks for the next round to start. It starts, and goes on, while
 * vsr_protocol_awaits says that a route waits for it. */
void vsr_reads_ask(const struct vsr *v, struct vsr_read_round *round);
uint32_t vsr_reads_round(const struct vsr *v,
                         const struct vsr_read_round *round);

#endif
