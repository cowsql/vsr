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

#ifdef VSR_JEPSEN_PROGRESS_TRACE
/* Three sticky bytes in the trial's shared gate file (one per bit). The
 * controller sets them before and after the history's final-heal completion,
 * and before server teardown. No data about members flows to the controller. */
enum {
    VSR_JEPSEN_BEFORE_HEAL = 1u,
    VSR_JEPSEN_AFTER_HEAL = 2u,
    VSR_JEPSEN_ENDING = 4u,
    VSR_JEPSEN_ALL_GATES = 7u,
    VSR_JEPSEN_GATE_BYTES = 3u,
};

struct kv_aggregate_cut {
    struct vsr_jepsen_totals totals;
    uint64_t time;
    uint64_t min_ns[VSR_JEPSEN_REASONS], max_ns[VSR_JEPSEN_REASONS];
};

struct kv_aggregate {
    struct vsr_jepsen_aggregate observed;
    struct kv_aggregate_cut current, last_check, early, late, stop;
    uint64_t start;
    unsigned seen, crossed;
};

static inline void kv_aggregate_begin(struct kv_aggregate *a, uint64_t time)
{
    a->start = a->current.time = a->last_check.time = time;
}

/* The declared state is stable between engine turns. Inside a turn with
 * changes we know only the whole interval in which the change(s) happened. */
static inline void kv_aggregate_time(struct kv_aggregate *a, uint64_t time,
                                     unsigned certain, unsigned possible)
{
    if (time < a->current.time) {
        a->observed.invalid = true;
        return;
    }
    uint64_t ns = time - a->current.time;
    a->current.time = time;
    for (unsigned i = 0; i < VSR_JEPSEN_REASONS; i++) {
        const unsigned bit = 1u << i;
        if ((certain & bit) != 0)
            a->current.min_ns[i] += ns;
        if ((possible & bit) != 0)
            a->current.max_ns[i] += ns;
    }
    a->current.totals = a->observed.totals;
}

/* time precedes the gate read. On a rising edge last_check precedes the
 * corresponding publication; the current turn end follows it. Keep only
 * these cumulative cuts, never a list of times or per-view measurements. */
static inline void kv_aggregate_before(struct kv_aggregate *a, uint64_t time,
                                       unsigned gates)
{
    a->crossed = gates & ~a->seen;
    a->seen |= gates;
    if ((a->crossed & VSR_JEPSEN_BEFORE_HEAL) != 0)
        a->early = a->last_check;
    if ((a->crossed & VSR_JEPSEN_ENDING) != 0)
        a->stop = a->last_check;
    unsigned open = a->observed.totals.open;
    kv_aggregate_time(a, time, open, open);
    a->last_check = a->current;
    a->observed.any = open;
    a->observed.changed = 0;
}

static inline void kv_aggregate_after(struct kv_aggregate *a, uint64_t lo,
                                      uint64_t hi)
{
    if (lo != a->current.time)
        a->observed.invalid = true;
    kv_aggregate_time(a, hi, a->observed.any & ~a->observed.changed,
                      a->observed.any);
    if ((a->crossed & VSR_JEPSEN_AFTER_HEAL) != 0)
        a->late = a->current;
}

static inline bool kv_aggregate_cut(FILE *file, const char *label,
                                    const struct kv_aggregate_cut *c, bool tail)
{
    if (fprintf(file, "%s %" PRIu64, label, c->time) < 0 ||
        (tail && fprintf(file, " %u", c->totals.open) < 0))
        return false;
    for (unsigned i = 0; i < VSR_JEPSEN_MILESTONES; i++)
        if (fprintf(file, " %" PRIu64, c->totals.milestones[i]) < 0)
            return false;
    for (unsigned i = 0; i < VSR_JEPSEN_REASONS; i++) {
        if (fprintf(file, " %" PRIu64 " %" PRIu64 " %" PRIu64, c->min_ns[i],
                    c->max_ns[i], c->totals.exited[i]) < 0 ||
            (tail && fprintf(file, " %" PRIu64, c->totals.resolved[i]) < 0))
            return false;
    }
    return fputc('\n', file) != EOF;
}

static inline bool kv_aggregate_write(FILE *file, struct kv_aggregate *a,
                                      uint32_t node, uint64_t time)
{
    unsigned open = a->observed.totals.open;
    kv_aggregate_time(a, time, open, open);
    if (fprintf(file, "aggregate-v1 %" PRIu32 " %" PRIu64 "\n", node,
                a->start) < 0)
        return false;
    if (a->observed.invalid)
        return fputs("unknown invalid observation\n", file) != EOF;
    if (a->seen != VSR_JEPSEN_ALL_GATES || a->late.time > a->stop.time)
        return fputs("unknown incomplete boundary coverage\n", file) != EOF;
    /* Carry the current wait mask only at the two end cuts: it is needed
     * for the right-censored count, not to characterize a member at heal. */
    return kv_aggregate_cut(file, "early", &a->early, false) &&
           kv_aggregate_cut(file, "late", &a->late, false) &&
           kv_aggregate_cut(file, "stop", &a->stop, true) &&
           kv_aggregate_cut(file, "end", &a->current, true);
}
#endif
#endif
