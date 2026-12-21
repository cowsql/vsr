#ifndef VSR_JEPSEN_TRACE_H
#define VSR_JEPSEN_TRACE_H

/* Temporary hosted-comparison observations. The kv host lends this buffer
 * for one loop turn. Hooks only copy scalars; no clocks, I/O or callbacks. */
#include "vsr.h"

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

struct vsr_jepsen_turn {
    uint32_t count;
    uint64_t dropped;
    struct vsr_jepsen_row rows[VSR_JEPSEN_TURN_ROWS];
};

#ifdef VSR_JEPSEN_PROGRESS_TRACE
extern _Thread_local struct vsr_jepsen_turn *vsr_jepsen_turn;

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
