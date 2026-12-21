/* Independent three-node timeline for run-ci-test, using the service's
 * writer. The final heal is at 9.5s, not its 9.0s invocation. Node 2 first
 * installs the old prefix, then chooses a new one and makes it effective
 * later. No message goes from node 1 to node 3 despite the accepted queue.
 * Cohort histories also place a bridge at 1.1s..8.5s, with an old choice
 * repeated and then (except in the silent variant) a higher choice. */
#include "config.h"

#ifdef VSR_JEPSEN_PROGRESS_TRACE
#define HAVE_OBSERVED_CORE 1
#include "lib/memory_cluster.h"
#else
#define VSR_JEPSEN_PROGRESS_TRACE 1 /* Exercise the writer in either build. */
#endif
#include "kv-progress.h"
#include "lib/check.h"

#include <string.h>

#define ORIGIN UINT64_C(100000000000)
#define MS UINT64_C(1000000)

#ifndef HAVE_OBSERVED_CORE
_Thread_local struct vsr_jepsen_turn *vsr_jepsen_turn;
#endif
static struct vsr_jepsen_turn aggregate_turn;

static void observed(struct kv_aggregate *a, uint64_t ms, uint64_t width_ns,
                     unsigned gates, uint64_t view, unsigned wait, int hit)
{
    const uint64_t lo = ORIGIN + ms * MS;
    kv_aggregate_before(a, lo, gates);
    vsr_jepsen_wait(&a->observed, 0, view, wait, false);
    if (hit >= 0)
        vsr_jepsen_milestone(&a->observed, 0, view, (unsigned)hit);
    kv_aggregate_after(a, lo, lo + width_ns);
}

#ifdef HAVE_OBSERVED_CORE
/* Exercise an actual core declaration: a LOAD becomes old enough to set the
 * public flag, but this boot is not blocked in a view-establishment phase. */
static void unrelated_load(const char *path)
{
    const struct vsr_member members[] = {{.id = 3, .role = VSR_MEMBER_FULL}};
    const struct vsr_membership group = {0, members, 1, 0};
    struct mem_cluster *cluster = mem_cluster_create();
    const struct vsr_options options = mem_options(3, &group);
    struct mem_node *node = mem_cluster_add(cluster, &options);
    struct kv_aggregate a = {0};
    kv_aggregate_begin(&a, ORIGIN - MS);
    aggregate_turn.aggregate = &a.observed;
    const struct {
        uint64_t ms;
        unsigned gate;
    } turns[] = {{9400, 0}, {9450, 0},  {9480, 1},
                 {9520, 3}, {11500, 3}, {11800, 7}};
    for (size_t i = 0; i < sizeof(turns) / sizeof(*turns); i++) {
        uint64_t lo = ORIGIN + turns[i].ms * MS;
        kv_aggregate_before(&a, lo, turns[i].gate);
        aggregate_turn.count = 0;
        vsr_jepsen_turn = &aggregate_turn;
        (void)mem_node_time(node, lo);
        vsr_jepsen_turn = NULL;
        kv_aggregate_after(&a, lo, lo + 100000);
    }
    CHECK(mem_node_effects(node) == 1);
    CHECK(mem_node_effect(node, 0)->type == VSR_OP_LOAD);
    struct vsr_status status;
    vsr_get_status(mem_node_core(node), &status);
    CHECK(status.state == VSR_STATE_STARTING);
    CHECK((status.waiting & VSR_WAITING_LOAD) != 0);
    CHECK(a.observed.totals.open == 0);
    FILE *file = fopen(path, "w");
    CHECK(file != NULL);
    CHECK(kv_aggregate_write(file, &a, 3, ORIGIN + 12000 * MS));
    CHECK(fclose(file) == 0);
    mem_cluster_destroy(cluster);
}
#endif

/* A pre-heal quorum (also seen in a renewed voting round), followed by an
 * installation and a refused NEW then two admitted copies. STORE crosses
 * heal, LOAD closes at a view exit, ROOM is still open at the common end.
 * A decoded NEW, a refused NEW of a different view, and an unrelated
 * LOAD with no declared phase wait must not become progress or blocked time. */
static void aggregate(uint32_t id, const char *path, const char *mode)
{
#ifdef HAVE_OBSERVED_CORE
    if (id == 3) {
        unrelated_load(path);
        return;
    }
#endif
    struct kv_aggregate a = {0};
    kv_aggregate_begin(&a, ORIGIN - MS);
    unsigned store = id == 1 ? 1u << VSR_JEPSEN_STORE : 0;
    unsigned load = id == 1 ? 1u << VSR_JEPSEN_LOAD : 0;
    unsigned room = id == 1 ? 1u << VSR_JEPSEN_ROOM : 0;
    const unsigned before = VSR_JEPSEN_BEFORE_HEAL;
    const unsigned after = before | VSR_JEPSEN_AFTER_HEAL;
    const unsigned ending = after | VSR_JEPSEN_ENDING;
    const uint64_t primary_view = 2 + id;
    observed(&a, 9380, 0, 0, primary_view, 0, id == 1 ? VSR_JEPSEN_VOTES : -1);
    observed(&a, 9400, 0, 0, primary_view, store, -1);
    observed(&a, 9450, 0, 0, primary_view, store, -1);
    bool fringe = id == 2 && strcmp(mode, "progress-aggregate-fringe") == 0;
    observed(&a, 9480, fringe ? 40 * MS : 0, before, primary_view, store,
             fringe ? VSR_JEPSEN_VOTES : -1);
    observed(&a, 9520, 0, after, primary_view, store, -1);
    observed(&a, 9900, 0, after, primary_view, 0, -1);
    if (id == 1) {
        observed(&a, 9910, 0, after, primary_view, 0, VSR_JEPSEN_VOTES);
        observed(&a, 9920, 0, after, primary_view, 0, VSR_JEPSEN_SELECTED);
        observed(&a, 9940, 0, after, primary_view, 0, VSR_JEPSEN_INSTALLED);
        uint64_t lo = ORIGIN + 9970 * MS;
        kv_aggregate_before(&a, lo, after);
        aggregate_turn.count = 0;
        aggregate_turn.aggregate = &a.observed;
        vsr_jepsen_turn = &aggregate_turn;
        struct vsr_message new = {
            .type = VSR_MSG_START_VIEW, .view = primary_view, .from = 1};
        vsr_jepsen_message('X', &new, 2);
        vsr_jepsen_message('Q', &new, 2);
        vsr_jepsen_message('Q', &new, 3);
        new.view = primary_view + 3;
        vsr_jepsen_message('X', &new, 3);
        new.view = primary_view + 1;
        new.from = 2;
        vsr_jepsen_message('R', &new, 1);
        struct vsr_message vote = {.type = VSR_MSG_DO_VIEW_CHANGE,
                                   .view = primary_view + 3,
                                   .from = 2};
        vsr_jepsen_message('R', &vote, 1);
        vote.from = 3;
        vsr_jepsen_message('R', &vote, 1);
        vsr_jepsen_turn = NULL;
        kv_aggregate_after(&a, lo, lo);
    }
    observed(&a, 10000, 0, after, primary_view + 1, load, -1);
    observed(&a, 10400, 0, after, primary_view + 2, 0, -1);
    observed(&a, 11000, 0, after, primary_view + 2, room, -1);
    observed(&a, 11500, 0, after, primary_view + 2, room, -1);
    bool incomplete =
        id == 2 && strcmp(mode, "progress-aggregate-incomplete") == 0;
    observed(&a, 11800, 0, incomplete ? after : ending, primary_view + 2, room,
             -1);
    if (fringe) {
        observed(&a, 11900, 20 * MS, ending, primary_view + 2,
                 1u << VSR_JEPSEN_LOAD, -1);
        observed(&a, 12050, 0, ending, primary_view + 3, 0, VSR_JEPSEN_VOTES);
    }
    FILE *file = fopen(path, "w");
    CHECK(file != NULL);
    CHECK(kv_aggregate_write(file, &a, id,
                             ORIGIN + (id == 2 ? 12100 : 12000) * MS));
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
    uint64_t end = id == 3 && strcmp(mode, "progress-limit") == 0 ? 10000
                   : id == 2 && strncmp(mode, "progress-aggregate", 18) == 0
                       ? 12100
                       : 12000;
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
