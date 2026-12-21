#ifndef KV_PROGRESS_H
#define KV_PROGRESS_H

/* Temporary on-disk format shared with the Jepsen reporter fixture. All
 * writes are outside engine turns; a missing footer means unknown coverage. */
#include "jepsen-trace.h"

#include <inttypes.h>
#include <stdbool.h>
#include <stdio.h>

struct kv_progress {
    FILE *file;
    uint64_t written;
    uint64_t dropped;
};

static inline bool kv_progress_begin(FILE *file, uint32_t node, uint64_t time)
{
    return fprintf(file, "trace-v1 %" PRIu32 " %" PRIu64 "\n", node, time) >= 0;
}

static inline bool kv_progress_row(FILE *file, const struct vsr_jepsen_row *r)
{
    if (r->kind == 'C') {
        return fprintf(file,
                       "C %" PRIu64 " %" PRIu64 " %" PRIu64 " %" PRIu64 "\n",
                       r->epoch, r->view, r->before, r->number) >= 0;
    }
    if (r->kind == 'A') {
        return fprintf(file,
                       "A %" PRIu64 " %" PRIu64 " %" PRIu64 " %" PRIu64
                       " %" PRIu64 " %" PRIu64 "\n",
                       r->epoch, r->view, r->from, r->state, r->before,
                       r->number) >= 0;
    }
    return fprintf(file,
                   "%c %s %" PRIu64 " %" PRIu64 " %" PRIu64 " %" PRIu64
                   " %" PRIu64 " %" PRIu64 " %" PRIu64 " %" PRIu64 " %" PRIu64
                   " %" PRIu64 " %" PRIu64 " %" PRIu64 " %" PRIu64 " %" PRIu64
                   "\n",
                   r->kind, r->message, r->epoch, r->view, r->from, r->to,
                   r->number, r->nonce.incarnation.hi, r->nonce.incarnation.lo,
                   r->nonce.counter, r->revision.incarnation.hi,
                   r->revision.incarnation.lo, r->revision.sequence,
                   r->last_normal, r->committed, r->log_begin) >= 0;
}

static inline bool kv_progress_turn(struct kv_progress *p, uint64_t lo,
                                    uint64_t hi,
                                    const struct vsr_jepsen_turn *turn)
{
    uint32_t count = turn->count;
    if (count > VSR_JEPSEN_FILE_ROWS - p->written)
        count = (uint32_t)(VSR_JEPSEN_FILE_ROWS - p->written);
    uint64_t lost = turn->dropped + (turn->count - count);
    bool first_gap = p->dropped == 0 && lost != 0;
    p->dropped += lost;
    if (count == 0 && !first_gap)
        return true;
    if (fprintf(p->file,
                "turn %" PRIu64 " %" PRIu64 " %" PRIu32 " %" PRIu64 "\n", lo,
                hi, count, lost) < 0)
        return false;
    for (uint32_t i = 0; i < count; ++i)
        if (!kv_progress_row(p->file, &turn->rows[i]))
            return false;
    p->written += count;
    return true;
}

static inline bool kv_progress_end(const struct kv_progress *p, uint64_t time)
{
    return fprintf(p->file, "end %" PRIu64 " %" PRIu64 " %" PRIu64 "\n", time,
                   p->written, p->dropped) >= 0;
}
#endif
