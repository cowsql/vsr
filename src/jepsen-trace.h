#ifndef VSR_JEPSEN_TRACE_H
#define VSR_JEPSEN_TRACE_H

/* Temporary hosted-comparison observations. The kv host lends this buffer
 * for one loop turn. Hooks only update scalars; no clocks, I/O or callbacks. */
#include "vsr.h"

#include <stdbool.h>

#define VSR_JEPSEN_TURN_ROWS 1024u
#define VSR_JEPSEN_FILE_ROWS 262144u

struct vsr_jepsen_row {
    char kind; /* C choice, A effective, Q queued, X refused, R decoded. */
    const char *message;
    uint64_t epoch, view, from, to, number, before, state;
    struct vsr_nonce nonce;
    struct vsr_revision revision;
    uint64_t last_normal, committed, log_begin;
};

enum vsr_jepsen_milestone {
    VSR_JEPSEN_VOTES,
    VSR_JEPSEN_SELECTED,
    VSR_JEPSEN_INSTALLED,
    VSR_JEPSEN_NEW,
    VSR_JEPSEN_MILESTONES,
};

enum vsr_jepsen_reason {
    VSR_JEPSEN_STORE,
    VSR_JEPSEN_LOAD,
    VSR_JEPSEN_ROOM,
    VSR_JEPSEN_CALL_QUORUM,
    VSR_JEPSEN_VOTE_QUORUM,
    VSR_JEPSEN_FETCH_RETRY,
    VSR_JEPSEN_REASONS,
};

/* No identities in the totals. One high-water view per milestone is enough
 * in the fixed membership: core views advance and SENDs pass to the queue
 * in emission order, including when a core step produces several SENDs. */
struct vsr_jepsen_totals {
    uint64_t milestones[VSR_JEPSEN_MILESTONES];
    uint64_t exited[VSR_JEPSEN_REASONS], resolved[VSR_JEPSEN_REASONS];
    unsigned open;
};

struct vsr_jepsen_aggregate {
    struct vsr_jepsen_totals totals;
    uint64_t last[VSR_JEPSEN_MILESTONES], view;
    unsigned changed, any;
    bool invalid;
};

struct vsr_jepsen_turn {
    struct vsr_jepsen_aggregate *aggregate;
    uint32_t count;
    uint64_t dropped;
    struct vsr_jepsen_row rows[VSR_JEPSEN_TURN_ROWS];
};

#ifdef VSR_JEPSEN_PROGRESS_TRACE
extern _Thread_local struct vsr_jepsen_turn *vsr_jepsen_turn;

static inline struct vsr_jepsen_aggregate *vsr_jepsen_observer(void)
{
    return vsr_jepsen_turn == NULL ? NULL : vsr_jepsen_turn->aggregate;
}

static inline void vsr_jepsen_milestone(struct vsr_jepsen_aggregate *a,
                                        uint64_t epoch, uint64_t view,
                                        unsigned kind)
{
    if (a == NULL)
        return;
    uint64_t *n = &a->totals.milestones[kind];
    if (epoch != 0 || (*n != 0 && view < a->last[kind]))
        a->invalid = true;
    else if (*n == 0 || view > a->last[kind]) {
        a->last[kind] = view;
        ++*n;
    }
}

static inline void vsr_jepsen_wait(struct vsr_jepsen_aggregate *a,
                                   uint64_t epoch, uint64_t view, unsigned wait,
                                   bool leaving)
{
    unsigned old = a->totals.open;
    bool exit = leaving || view != a->view;
    if (epoch != 0 || view < a->view)
        a->invalid = true;
    for (unsigned i = 0; i < VSR_JEPSEN_REASONS; i++) {
        const unsigned bit = 1u << i;
        if ((old & bit) != 0) {
            if (exit)
                a->totals.exited[i]++;
            else if ((wait & bit) == 0)
                a->totals.resolved[i]++;
        }
    }
    a->totals.open = wait;
    a->view = view;
    a->any |= wait;
    a->changed |= old ^ wait;
}

static inline void vsr_jepsen_record(struct vsr_jepsen_row row)
{
    struct vsr_jepsen_turn *turn = vsr_jepsen_turn;
    if (turn != NULL) {
        if (turn->count < VSR_JEPSEN_TURN_ROWS)
            turn->rows[turn->count++] = row;
        else
            turn->dropped++;
    }
}

static inline void vsr_jepsen_message(char kind, const struct vsr_message *m,
                                      uint64_t to)
{
    if (vsr_jepsen_turn == NULL || m == NULL)
        return;
    struct vsr_jepsen_row row = {.kind = kind,
                                 .epoch = m->epoch,
                                 .view = m->view,
                                 .from = m->from,
                                 .to = to,
                                 .number = m->number};
    const struct vsr_log_state *offer = NULL;
    if (m->type == VSR_MSG_START_VIEW_CHANGE) {
        row.message = "call";
        if (m->body != NULL)
            row.nonce = *(const struct vsr_nonce *)m->body;
    } else if (m->type == VSR_MSG_DO_VIEW_CHANGE) {
        row.message = "vote";
        const struct vsr_recovery *vote = m->body;
        if (vote != NULL) {
            row.nonce = vote->nonce;
            offer = vote->state;
        }
    } else if (m->type == VSR_MSG_START_VIEW) {
        row.message = "new";
        if (kind == 'Q')
            vsr_jepsen_milestone(vsr_jepsen_observer(), m->epoch, m->view,
                                 VSR_JEPSEN_NEW);
        offer = m->body;
    } else {
        return;
    }
    if (offer != NULL) {
        row.revision = offer->revision;
        row.last_normal = offer->last_normal_view;
        row.committed = offer->committed;
        row.log_begin = offer->log_begin;
    }
    vsr_jepsen_record(row);
}
#endif
#endif
