#include "config.h"

#include "fuzzy/iocluster.h"

#include "lib/check.h"
#include "vsr-sim.h"

#include <inttypes.h>
#include <string.h>

/*
 * Flag 1024, kernel shortages (docs/design/iocluster.md "Actions"). For a
 * drawn span, on a drawn member's node, either its link, listener and
 * slot-clear records fail with one errno of decisions/errno-classes'
 * shortage or environment list, in the kernel before they run or once they
 * ran as Linux would have them (iow_fail_kinds), or its engine submissions
 * are refused with a shortage errno after a drawn prefix is taken
 * (iow_fail_submit). The node's connections are reset when the span begins
 * and, one step in two, while it lasts, so that its peers dial it and its
 * listener accepts under the rules. `tick` ends the spans that have run
 * their time or whose node was started again (a restart gives the node a
 * new hook); `stop` clears every rule and refusal of every node.
 *
 * Every errno drawn is one the engine waits out: I5 says no engine stops.
 */

#define KERNEL_WEIGHT 3u
#define KERNEL_SPAN_MAX 16u     /* A span's longest, in view timeouts. */
#define KERNEL_TAKE_MAX 4u      /* A refused call's longest prefix. */
#define KERNEL_FOREVER 1000000u /* A rule's count: more than a span marks. */

enum kernel_kind { KERNEL_NONE, KERNEL_RECORDS, KERNEL_SUBMISSIONS };

struct kernel_span {
    uint32_t kind;
    const struct iow_errno *error;
    uint32_t take;        /* KERNEL_SUBMISSIONS: the prefix taken. */
    uint32_t incarnation; /* The node's when the span began. */
    uint32_t refused;     /* The hook's refused calls when it began. */
    uint64_t end_ns;      /* World time. */
    struct iow_kinds k;   /* KERNEL_RECORDS: the rules' context and hits. */
};

/* Index i is member i's node. */
static struct kernel_span spans[IOW_NODES];

/* The run's, traced at stop. */
static struct {
    uint32_t records; /* Spans of each kind. */
    uint32_t submissions;
    uint64_t marked;  /* Records the rules failed. */
    uint64_t accepts; /* ACCEPTs among them. */
    uint64_t refused; /* Submission calls refused. */
} totals;

static struct iow_node *node_of(uint32_t index)
{
    return ioc.member[index].app->node;
}

/* Every open connection between the member's node and its peers. */
static void kernel_reset(uint32_t index)
{
    for (uint32_t j = 0; j < ioc.members; ++j) {
        if (j != index) {
            vsr_sim_reset(iow.sim, index, j);
        }
    }
}

static uint64_t marked_of(const struct iow_kinds *k)
{
    uint64_t marked = 0;

    for (uint32_t i = 0; i < VSR_IO_SLOT_KINDS; ++i) {
        marked += k->hits[i];
    }
    return marked;
}

/* Clears the span's fault and counts what it did. */
static void kernel_end(uint32_t index)
{
    struct kernel_span *span = &spans[index];
    struct iow_node *n = node_of(index);
    bool same = n->incarnation == span->incarnation;

    if (span->kind == KERNEL_RECORDS) {
        uint64_t marked = marked_of(&span->k);

        iow_rules_clear(n);
        totals.marked += marked;
        totals.accepts += span->k.accepts;
        ioc_trace("kernel: member %u records %s end: %" PRIu64
                  " failed, %" PRIu64 " ACCEPT%s",
                  index + 1, span->error->name, marked, span->k.accepts,
                  same ? "" : " (started again)");
    } else if (span->kind == KERNEL_SUBMISSIONS) {
        uint32_t refused = same ? n->hook.refused - span->refused : 0;

        iow_fail_submit(n, 0, 0);
        totals.refused += refused;
        ioc_trace("kernel: member %u submissions %s end: %u refused%s",
                  index + 1, span->error->name, refused,
                  same ? "" : " (started again)");
    }
    memset(span, 0, sizeof(*span));
}

static void kernel_configure(void)
{
    memset(spans, 0, sizeof(spans));
    memset(&totals, 0, sizeof(totals));
}

/* Members whose node is up and has no span. */
static uint32_t candidates(uint32_t *out)
{
    uint32_t count = 0;

    for (uint32_t i = 0; i < ioc.members; ++i) {
        if (ioc_up(i) && spans[i].kind == KERNEL_NONE) {
            out[count++] = i;
        }
    }
    return count;
}

static uint32_t kernel_weight(void)
{
    uint32_t out[IOW_NODES];

    return !ioc.ending && candidates(out) > 0 ? KERNEL_WEIGHT : 0;
}

static void kernel_act(void)
{
    uint32_t out[IOW_NODES];
    uint32_t count = candidates(out);
    uint32_t index;
    struct kernel_span *span;
    struct iow_node *n;

    CHECK(!ioc.ending && count > 0);
    index = out[ioc_draw(count)];
    span = &spans[index];
    n = node_of(index);
    memset(span, 0, sizeof(*span));
    span->incarnation = n->incarnation;
    span->end_ns = iow_now() + (uint64_t)(1 + ioc_draw(KERNEL_SPAN_MAX)) *
                                   ioc.sizes.view_timeout_ns;
    if (ioc_draw(3) != 0) {
        span->kind = KERNEL_RECORDS;
        span->error = ioc_draw(2) == 0
                          ? &iow_shortage[ioc_draw(IOW_SHORTAGES)]
                          : &iow_environment[ioc_draw(IOW_ENVIRONMENTS)];
        iow_fail_kinds(n, &span->k, IOW_LINK_KINDS, span->error->value,
                       KERNEL_FOREVER);
        totals.records++;
        ioc_trace("kernel: member %u records %s for %" PRIu64 " ms", index + 1,
                  span->error->name, (span->end_ns - iow_now()) / IOW_MS);
    } else {
        span->kind = KERNEL_SUBMISSIONS;
        span->error = &iow_shortage[ioc_draw(IOW_SHORTAGES)];
        span->take = ioc_draw(KERNEL_TAKE_MAX + 1);
        span->refused = n->hook.refused;
        iow_fail_submit(n, -span->error->value, span->take);
        totals.submissions++;
        ioc_trace("kernel: member %u submissions %s after %u for %" PRIu64
                  " ms",
                  index + 1, span->error->name, span->take,
                  (span->end_ns - iow_now()) / IOW_MS);
    }
    kernel_reset(index);
}

static void kernel_tick(void)
{
    for (uint32_t i = 0; i < ioc.members; ++i) {
        const struct kernel_span *span = &spans[i];

        if (span->kind == KERNEL_NONE) {
            continue;
        }
        if (node_of(i)->incarnation != span->incarnation ||
            iow_now() >= span->end_ns) {
            kernel_end(i);
        } else if (ioc_up(i) && ioc_draw(2) == 0) {
            kernel_reset(i);
        }
    }
}

static void kernel_stop(void)
{
    for (uint32_t i = 0; i < ioc.members; ++i) {
        kernel_end(i);
    }
    for (uint32_t i = 0; i < iow.nodes; ++i) {
        iow_rules_clear(&iow.node[i]);
        iow_fail_submit(&iow.node[i], 0, 0);
    }
    ioc_trace("kernel: %u record spans, %u submission spans; %" PRIu64
              " records failed, %" PRIu64 " ACCEPT, %" PRIu64
              " submissions refused",
              totals.records, totals.submissions, totals.marked, totals.accepts,
              totals.refused);
}

const struct ioc_family ioc_kernel = {.name = "kernel",
                                      .flag = IOC_KERNEL,
                                      .configure = kernel_configure,
                                      .weight = kernel_weight,
                                      .act = kernel_act,
                                      .tick = kernel_tick,
                                      .stop = kernel_stop};
