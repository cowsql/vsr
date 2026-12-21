#include "config.h"

#include "fuzzy/iocluster.h"

#include "lib/check.h"
#include "vsr-sim.h"

#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

/*
 * The seeded I/O scheduler's network families (docs/design/iocluster.md
 * "Actions", flags 4 and 128): partitions between the nodes, those that hold no
 * replica too, and the world's network faults drawn anew, set back, or a
 * pair's connections reset. Flag 2048 makes TCP data held by a partition
 * wait for retransmission instead of stalling the connection until reset.
 * Neither family takes state away, so neither counts in the failure budget;
 * each undoes what it made at the end phase.
 */

/* In [low, high]. */
static uint32_t draw_range(uint32_t low, uint32_t high)
{
    CHECK(low <= high);
    return low + ioc_draw(high - low + 1);
}

/* -------------------------------------------------------------------------
 * Flag 4: partitions
 * ---------------------------------------------------------------------- */

/* Which pairs of nodes are cut, both ways. */
static bool cut[IOW_NODES][IOW_NODES];

struct pair {
    uint32_t a;
    uint32_t b;
};

/* The pairs of nodes that are cut (want true) or not; returns how many. */
static uint32_t pairs(bool want, struct pair *out)
{
    uint32_t count = 0;

    for (uint32_t a = 0; a < ioc.nodes; ++a) {
        for (uint32_t b = a + 1; b < ioc.nodes; ++b) {
            if (cut[a][b] == want) {
                out[count].a = a;
                out[count].b = b;
                count++;
            }
        }
    }
    return count;
}

static void set_cut(uint32_t a, uint32_t b, bool value)
{
    vsr_sim_partition(iow.sim, a, b, value ? 1 : 0);
    cut[a][b] = value;
    cut[b][a] = value;
}

/* Before the world opens: nothing is cut, also after a campaign's failed
 * seed. */
static void partitions_configure(void)
{
    memset(cut, 0, sizeof(cut));
    if ((ioc.profile & IOC_PARTITION_RETRANSMIT) != 0) {
        ioc.faults.network.partition_retransmit = 1;
        ioc_header("  partitions: TCP retransmission on surviving connections");
    }
}

static uint32_t partitions_weight(void)
{
    return 2;
}

static void heal_all(void)
{
    for (uint32_t a = 0; a < ioc.nodes; ++a) {
        for (uint32_t b = a + 1; b < ioc.nodes; ++b) {
            if (cut[a][b]) {
                set_cut(a, b, false);
            }
        }
    }
}

static void partitions_act(void)
{
    struct pair whole[IOW_NODES * IOW_NODES];
    struct pair severed[IOW_NODES * IOW_NODES];
    uint32_t joined[IOW_NODES];
    uint32_t whole_count = pairs(false, whole);
    uint32_t severed_count = pairs(true, severed);
    uint32_t joined_count = 0;
    uint32_t weights[4];
    uint32_t pick;

    /* A node that some other node still reaches may be isolated. */
    for (uint32_t i = 0; i < ioc.nodes; ++i) {
        for (uint32_t j = 0; j < ioc.nodes; ++j) {
            if (j != i && !cut[i][j]) {
                joined[joined_count++] = i;
                break;
            }
        }
    }
    weights[0] = whole_count > 0 ? 3 : 0;   /* Cut a pair. */
    weights[1] = joined_count > 0 ? 1 : 0;  /* Isolate a node. */
    weights[2] = severed_count > 0 ? 3 : 0; /* Heal a pair. */
    weights[3] = severed_count > 0 ? 1 : 0; /* Heal everything. */
    pick = ioc_draw(weights[0] + weights[1] + weights[2] + weights[3]);
    if (pick < weights[0]) {
        const struct pair p = whole[ioc_draw(whole_count)];

        set_cut(p.a, p.b, true);
        ioc_trace("partition: cut members %u and %u", p.a + 1, p.b + 1);
    } else if ((pick -= weights[0]) < weights[1]) {
        const uint32_t node = joined[ioc_draw(joined_count)];

        vsr_sim_isolate(iow.sim, node, 1);
        for (uint32_t j = 0; j < ioc.nodes; ++j) {
            if (j != node) {
                cut[node][j] = true;
                cut[j][node] = true;
            }
        }
        ioc_trace("partition: isolate member %u", node + 1);
    } else if ((pick -= weights[1]) < weights[2]) {
        const struct pair p = severed[ioc_draw(severed_count)];

        set_cut(p.a, p.b, false);
        ioc_trace("partition: heal members %u and %u", p.a + 1, p.b + 1);
    } else {
        heal_all();
        ioc_trace("partition: heal all");
    }
}

static void partitions_stop(void)
{
    heal_all();
    ioc_trace("partition: healed at the end");
}

const struct ioc_family ioc_partitions = {.name = "partitions",
                                          .flag = IOC_PARTITIONS,
                                          .configure = partitions_configure,
                                          .weight = partitions_weight,
                                          .act = partitions_act,
                                          .stop = partitions_stop};

/* -------------------------------------------------------------------------
 * Flag 128: network faults
 * ---------------------------------------------------------------------- */

/* The world's network faults differ from those at open (ioc.faults). */
static bool faulted;

/* Before the world opens: it opens with ioc.faults, also after a
 * campaign's failed seed. */
static void network_configure(void)
{
    faulted = false;
}

static uint32_t network_weight(void)
{
    return 2;
}

/* One in two none, else from 1 to `most` ppm. */
static uint32_t draw_ppm(uint32_t most)
{
    return ioc_draw(2) == 0 ? 0 : draw_range(1, most);
}

/* Gives the world `network` and the disk and clock faults it had at open,
 * which other families may have drawn. */
static void set_network(const struct vsr_sim_network_faults *network)
{
    struct vsr_sim_faults faults = ioc.faults;

    faults.network = *network;
    vsr_sim_set_faults(iow.sim, &faults);
}

static void draw_faults(void)
{
    struct vsr_sim_network_faults n = ioc.faults.network;

    n.drop_ppm = draw_ppm(20000);
    n.corrupt_ppm = draw_ppm(10000);
    n.reset_ppm = draw_ppm(5000);
    n.split_ppm = draw_ppm(1000000);
    n.delay_min_ns = (uint64_t)draw_range(1, 100) * 1000;
    n.delay_max_ns = n.delay_min_ns + (uint64_t)draw_range(20, 5000) * 1000;
    set_network(&n);
    faulted = true;
    ioc_trace(
        "network: drop %u corrupt %u reset %u split %u ppm, delay %" PRIu64
        " to %" PRIu64 " us",
        n.drop_ppm, n.corrupt_ppm, n.reset_ppm, n.split_ppm,
        n.delay_min_ns / 1000, n.delay_max_ns / 1000);
}

static void network_act(void)
{
    uint32_t weights[3];
    uint32_t pick;

    weights[0] = 2;               /* Draw the faults anew. */
    weights[1] = faulted ? 1 : 0; /* Set them back to none. */
    weights[2] = 2;               /* Reset a pair's connections. */
    pick = ioc_draw(weights[0] + weights[1] + weights[2]);
    if (pick < weights[0]) {
        draw_faults();
    } else if ((pick -= weights[0]) < weights[1]) {
        set_network(&ioc.faults.network);
        faulted = false;
        ioc_trace("network: faults none");
    } else {
        const uint32_t a = ioc_draw(ioc.nodes);
        const uint32_t b = (a + 1 + ioc_draw(ioc.nodes - 1)) % ioc.nodes;

        vsr_sim_reset(iow.sim, a, b);
        ioc_trace("network: reset members %u and %u", a + 1, b + 1);
    }
}

static void network_stop(void)
{
    set_network(&ioc.faults.network);
    faulted = false;
    ioc_trace("network: faults none at the end");
}

const struct ioc_family ioc_network = {.name = "network",
                                       .flag = IOC_NETWORK,
                                       .configure = network_configure,
                                       .weight = network_weight,
                                       .act = network_act,
                                       .stop = network_stop};
