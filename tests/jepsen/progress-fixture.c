/* Independent three-node timeline for run-ci-test, using the service's
 * writer. The final heal is at 9.5s, not its 9.0s invocation. Node 2 first
 * installs the old prefix, then chooses a new one and makes it effective
 * later. No message goes from node 1 to node 3 despite the accepted queue.
 * Cohort histories also place a bridge at 1.1s..8.5s, with an old choice
 * repeated and then (except in the silent variant) a higher choice. */
#include "config.h"

#include "kv-progress.h"
#include "lib/check.h"

#include <string.h>

#define ORIGIN UINT64_C(100000000000)
#define MS UINT64_C(1000000)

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
        id == 3 && strcmp(mode, "progress-limit") == 0 ? 10000 : 12000;
    CHECK(kv_progress_end(&p, ORIGIN + end * MS));
    CHECK(fclose(p.file) == 0);
}

int main(int argc, char **argv)
{
    CHECK(argc == 2);
    node(1, "n1/progress.log", argv[1]);
    node(2, "n2/progress.log", argv[1]);
    node(3, "n3/progress.log", argv[1]);
    return 0;
}
