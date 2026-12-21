/* Independent three-node timeline for run-ci-test, using the service's
 * writer. The final heal is at 9.5s, not its 9.0s invocation. Node 2 first
 * installs the old prefix, then chooses a new one and makes it effective
 * later. No message goes from node 1 to node 3 despite the accepted queue.
 * Cohort histories also place a bridge at 1.1s..8.5s, with an old choice
 * repeated and then (except in the silent variant) a higher choice. */
#include "config.h"

#ifndef VSR_JEPSEN_PROGRESS_TRACE
#define VSR_JEPSEN_PROGRESS_TRACE 1 /* Exercise the writer in either build. */
#endif
#include "kv-progress.h"
#include "lib/check.h"

#include <string.h>

#define ORIGIN UINT64_C(100000000000)
#define MS UINT64_C(1000000)

_Thread_local struct vsr_jepsen_turn *vsr_jepsen_turn;
static struct vsr_jepsen_turn aggregate_turn;

static void observed(struct kv_aggregate *a, uint64_t ms, uint64_t width_ns,
                     unsigned gates, uint64_t view, unsigned wait, int hit)
{
    const uint64_t lo = ORIGIN + ms * MS;
    kv_aggregate_before(a, lo, gates);
    vsr_jepsen_wait(&a->observed, 0, view, wait);
    if (hit >= 0)
        vsr_jepsen_milestone(&a->observed, 0, view, (unsigned)hit);
    kv_aggregate_after(a, lo, lo + width_ns);
}

/* A pre-heal quorum (also seen in a renewed voting round), followed by an
 * installation and a refused NEW then two admitted copies. STORE crosses
 * heal, LOAD closes at a view exit, ROOM is still open at the common end.
 * A decoded NEW, a refused NEW of a different view, and an unrelated
 * LOAD with no declared phase wait must not become progress or blocked time. */
static void aggregate(uint32_t id, const char *path, const char *mode)
{
    struct kv_aggregate a = {0};
    kv_aggregate_begin(&a, ORIGIN - MS);
    unsigned store = id == 1 ? 1u << VSR_JEPSEN_STORE : 0;
    unsigned load = id == 1 ? 1u << VSR_JEPSEN_LOAD : 0;
    unsigned room = id == 1 ? 1u << VSR_JEPSEN_ROOM : 0;
    const unsigned before = VSR_JEPSEN_BEFORE_HEAL;
    const unsigned after = before | VSR_JEPSEN_AFTER_HEAL;
    const unsigned ending = after | VSR_JEPSEN_ENDING;
    observed(&a, 9400, 0, 0, 4, store, id == 1 ? VSR_JEPSEN_VOTES : -1);
    observed(&a, 9450, 0, 0, 4, store, -1);
    observed(&a, 9480, 0, before, 4, store, -1);
    observed(&a, 9520, 0, after, 4, store, -1);
    if (id == 1) {
        observed(&a, 9600, 0, after, 4, store, VSR_JEPSEN_VOTES);
        observed(&a, 9700, 0, after, 4, store, VSR_JEPSEN_SELECTED);
        observed(&a, 9720, 0, after, 4, store, VSR_JEPSEN_INSTALLED);
        uint64_t lo = ORIGIN + 9750 * MS;
        kv_aggregate_before(&a, lo, after);
        aggregate_turn.count = 0;
        aggregate_turn.aggregate = &a.observed;
        vsr_jepsen_turn = &aggregate_turn;
        struct vsr_message new = {.type = VSR_MSG_START_VIEW, .view = 4, .from = 1};
        vsr_jepsen_message('X', &new, 2);
        vsr_jepsen_message('Q', &new, 2);
        vsr_jepsen_message('Q', &new, 3);
        new.view = 7;
        vsr_jepsen_message('X', &new, 3);
        vsr_jepsen_message('R', &new, 3);
        vsr_jepsen_turn = NULL;
        kv_aggregate_after(&a, lo, lo);
    }
    observed(&a, 9900, 0, after, 4, 0, -1);
    observed(&a, 10000, 0, after, 4, load, -1);
    observed(&a, 10400, 0, after, 5, 0, -1);
    observed(&a, 11000, 0, after, 5, room, -1);
    observed(&a, 11500, 0, after, 5, room, -1);
    observed(&a, 11800, 0, ending, 5, room, -1);
    if (id == 2 && strcmp(mode, "progress-aggregate-fringe") == 0) {
        observed(&a, 11900, 0, ending, 5, 1u << VSR_JEPSEN_LOAD,
                 VSR_JEPSEN_VOTES);
        observed(&a, 12050, 0, ending, 6, 0, -1);
    }
    FILE *file = fopen(path, "w");
    CHECK(file != NULL);
    CHECK(kv_aggregate_write(file, &a, id, ORIGIN + (id == 2 ? 12100 : 12000) * MS));
    CHECK(fclose(file) == 0);
}

static void record(struct kv_progress *p, uint64_t lo, uint64_t width_ns,
                   struct vsr_jepsen_row row)
{
    const struct vsr_jepsen_turn turn = {.count = 1, .rows = {row}};
    CHECK(kv_progress_turn(p, ORIGIN + lo * MS, ORIGIN + lo * MS + width_ns,
                           &turn));
}

static void commit(struct kv_progress *p, uint64_t ms, uint64_t width_ns,
                   char kind, uint64_t view, uint64_t from, uint64_t before,
                   uint64_t through)
{
    record(p, ms, width_ns,
           (struct vsr_jepsen_row){.kind = kind,
                                   .view = view,
                                   .from = from,
                                   .state = 3,
                                   .before = before,
                                   .number = through});
}

static void call(struct kv_progress *p, uint64_t ms, char kind, uint64_t to,
                 uint64_t counter)
{
    record(p, ms, 100000,
           (struct vsr_jepsen_row){.kind = kind,
                                   .message = "call",
                                   .view = 2,
                                   .from = 1,
                                   .to = to,
                                   .nonce = {{UINT64_MAX, 271}, counter}});
}

static void node(uint32_t id, const char *path, const char *mode)
{
    struct kv_progress p = {.file = fopen(path, "w")};
    CHECK(p.file != NULL);
    CHECK(kv_progress_begin(p.file, id, ORIGIN - MS));
    bool cohort = strncmp(mode, "progress-cohort", 15) == 0;
    if (id == 1) {
        if (cohort)
            commit(&p, 500, 100000, 'C', 1, 0, 0, 20);
        if (strcmp(mode, "progress-cohort-boundary") == 0)
            commit(&p, 8490, 20 * MS, 'C', 1, 0, 30, 35);
        commit(&p, 9200, 100000, 'C', 1, 0, 0, 40);
        commit(&p, 9300, 100000, 'A', 1, 1, 0, 40);
        if (strcmp(mode, "progress-overlap") == 0)
            commit(&p, 9490, 20 * MS, 'C', 1, 0, 40, 42);
        call(&p, 9600, 'Q', 2, 5);
        call(&p, 9630, 'Q', 3, 5);
        if (strcmp(mode, "progress-limit") == 0)
            commit(&p, 9990, 210 * MS, 'C', 1, 0, 40, 42);
        if (strcmp(mode, "progress-first-overlap") == 0)
            commit(&p, 10090, 30 * MS, 'C', 1, 0, 40, 42);
    } else if (id == 2) {
        if (cohort) {
            commit(&p, 2000, 100000, 'A', 1, 1, 0, 20);
            commit(&p, 2500, 100000, 'C', 2, 0, 0, 20);
            if (strcmp(mode, "progress-cohort-silent") != 0)
                commit(&p, 3100, 100000, 'C', 2, 0, 20, 30);
        }
        commit(&p, 9700, 100000, 'A', 1, 1, 0, 40);
        call(&p, 9900, 'R', 2, strcmp(mode, "progress-unmatched") == 0 ? 6 : 5);
        if (strcmp(mode, "progress-silent") != 0) {
            commit(&p, 10100, 100000, 'C', 2, 0, 40, 45);
            commit(&p, 10400, 100000, 'A', 2, 2, 40, 45);
        }
    } else if (strcmp(mode, "progress-lost") == 0) {
        const struct vsr_jepsen_turn turn = {.dropped = 1};
        CHECK(kv_progress_turn(&p, ORIGIN + 9750 * MS,
                               ORIGIN + 9750 * MS + 100000, &turn));
    } else if (strcmp(mode, "progress-cut") == 0) {
        call(&p, 9900, 'R', 3, 5);
    } else if (strcmp(mode, "progress-limit") != 0) {
        /* An old quorum prefix chosen here is still not new group work. */
        commit(&p, 9800, 100000, 'C', 2, 0, 0, 40);
    }
    uint64_t end =
        id == 3 && strcmp(mode, "progress-limit") == 0 ? 10000 :
        id == 2 && strncmp(mode, "progress-aggregate", 18) == 0 ? 12100 : 12000;
    CHECK(kv_progress_end(&p, ORIGIN + end * MS));
    CHECK(fclose(p.file) == 0);
}

int main(int argc, char **argv)
{
    CHECK(argc == 2);
    node(1, "n1/progress.log", argv[1]);
    node(2, "n2/progress.log", argv[1]);
    node(3, "n3/progress.log", argv[1]);
    if (strncmp(argv[1], "progress-aggregate", 18) == 0) {
        aggregate(1, "n1/view-aggregate", argv[1]);
        aggregate(2, "n2/view-aggregate", argv[1]);
        if (strcmp(argv[1], "progress-aggregate-missing") != 0)
            aggregate(3, "n3/view-aggregate", argv[1]);
    }
    return 0;
}
