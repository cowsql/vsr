#ifndef VSR_TEST_IOCLUSTER_H
#define VSR_TEST_IOCLUSTER_H

/*
 * The seeded I/O scheduler, tests/fuzzy/iocluster (docs/design/iocluster.md):
 * what its families of faults share. The program is one `main` in
 * iocluster.c, which also holds the base family, the configuration, the
 * oracles and the end phase; each other family lives in its own file,
 * iocluster_<name>.c, and is one line of the family table in iocluster.c.
 *
 * Rules every family keeps:
 * - Its hooks are called only when its flag is in the profile, so its draws,
 *   of ioc_draw or of the world (vsr_sim_random, faults it sets), happen
 *   only then (iocluster.md invariant 2).
 * - It draws nothing once ioc.ending is set; `stop` leaves no fault behind.
 * - It crashes only through ioc_crash, after ioc_may_lose, and marks damage
 *   through ioc_mark_damage before making it.
 */

#include "lib/io_world.h"
#include "lib/random.h"

#include <stdbool.h>
#include <stdint.h>

enum ioc_flag {
    IOC_WARM = 1u,       /* base */
    IOC_EXTREMES = 2u,   /* sizes change: edits the base's configuration */
    IOC_PARTITIONS = 4u, /* iocluster_network.c */
    IOC_HARSH = 8u,      /* iocluster_harsh.c */
    IOC_DISKS = 16u,     /* iocluster_disks.c */
    IOC_NETWORK = 128u,  /* iocluster_network.c */
    IOC_DAMAGE = 512u,   /* iocluster_damage.c */
    IOC_KERNEL = 1024u   /* iocluster_kernel.c */
}; /* 32, 64, 256: kept for later goals; refused. */

/* Clients a run may draw: the store's max_clients. */
#define IOC_CLIENTS 8u

struct ioc_member {
    struct iow_app *app;    /* Its replica, app->node its node; kept while
                               down. */
    bool down;              /* Crashed and not started again. */
    bool owes;              /* Owes a recovery from its peers
                               (iocluster.md "Failure budget"). */
    bool damaged;           /* Damage drawn since its last start: I3 and I4
                               relaxed for it. */
    bool ready_once;        /* Its store has been READY at least once. */
    uint64_t durable_floor; /* I3: the highest store `durable` read at any
                               crash since its last damage. */
    uint32_t owed_at;       /* Its node's incarnation when it last came to owe
                               or had damage drawn: `owes` and `damaged` end
                               at NORMAL in a later one. */
    bool recovering;        /* I3 waits for the READY of this start. */
    /* The node's own disk faults: the world's (ioc.faults.disk) at open; the
     * disk family owns capacity_bytes, error_ppm, error_ops and enospc_ppm,
     * the damage family bitrot_ppm. Applied by ioc_node_disk. */
    struct vsr_sim_disk_faults disk;
};

/* What the base draws before the world opens (iocluster.md "A run"). */
struct ioc_sizes {
    struct vsr_limits limits;
    struct vsr_io_limits io_limits;
    uint32_t extra_segments; /* 0: the log grows from the smallest to 8
                                slots; else fixed at the smallest plus this,
                                at most 8. */
    uint32_t max_entries;
    uint32_t write_behind_blocks; /* 0: flag 2's smallest, one byte. */
    uint32_t inflight_writes;
    uint32_t sync_mode; /* enum vsr_io_sync_mode */
    uint32_t direct_io;
    uint64_t flush_interval_ns;
    uint64_t heartbeat_ns;
    uint64_t view_timeout_ns;
    uint64_t retry_ns;
    uint64_t transfer_timeout_ns;
    uint64_t checkpoint_interval;
    /* Flag 2's (iocluster.md "Profile flags"): */
    uint32_t block_bytes; /* The world's: 512 without flag 2. */
    bool smallest;        /* The smallest log, write-behind and limits. */
    uint32_t segments;    /* With `smallest`: the log fixed at this many
                             slots, iow_smallest_segments; else 0. */
};

struct ioc_run {
    uint64_t seed;
    uint32_t profile;
    uint32_t steps;
    bool trace;
    uint32_t durability;          /* VSR_DURABLE or VSR_REPLICATED */
    uint32_t members;             /* 3..5 */
    uint32_t f;                   /* 2 with five members, else 1 */
    struct test_random random;    /* Stream 55, seeded with `seed`. */
    struct vsr_sim_faults faults; /* The world's at open: the base's draws,
                                     then each set family's configure. */
    struct iow_group group;
    struct ioc_member member[IOW_NODES]; /* Index i is node i, replica i+1. */
    bool ending; /* The end phase has begun: nothing draws a fault. */
    /* Added to contracts.md's: */
    uint32_t clients; /* 1..IOC_CLIENTS */
    struct ioc_sizes sizes;
    uint32_t step;     /* The action under way, from 0. */
    uint64_t crashes;  /* ioc_crash calls. */
    uint64_t restarts; /* ioc_restart calls. */
    uint64_t answers;  /* Requests answered as executed. */
    /* Called by ioc_restart between iow_restart and the attach, when set
     * (by a family's configure): the damage family removes files there. */
    void (*restarting)(uint32_t index);
};

extern struct ioc_run ioc;

/* A choice in [0, bound) from the run's stream; 0 when bound is 0. */
uint32_t ioc_draw(uint32_t bound);
/* One line of the action trace, printed only under `trace`, after the
 * world's time. */
void ioc_trace(const char *format, ...) __attribute__((format(printf, 1, 2)));
/* Appends one line to the run's header, printed before the run acts and
 * again when it fails in campaign mode; a family's configure may call it. */
void ioc_header(const char *format, ...) __attribute__((format(printf, 1, 2)));
/* Whether member `index` may now be crashed (damage false) or have damage
 * drawn on it (damage true) within the budget. */
bool ioc_may_lose(uint32_t index, bool damage);
/* Reads the store's `durable` into the floor when attached, sets what the
 * member owes, crashes its node (iow_crash). */
void ioc_crash(uint32_t index);
/* iow_restart, then attaches the member again with VSR_START_RECOVER and
 * the run's options; draws whether it fetches over a caller stream. */
void ioc_restart(uint32_t index);
/* Call before making damage on member `index`: it owes a recovery, I3 and I4
 * relax for it until it is NORMAL after its next start, its floor is 0. */
void ioc_mark_damage(uint32_t index);
/* Gives node `index` ioc.member[index].disk (vsr_sim_set_node_disk): the
 * only way a family changes a node's disk faults, so that two families'
 * fields compose. Each family sets only its own fields, from the world's
 * values back to them at its stop. Hangs (vsr_sim_disk_hang_ops) are the
 * disk family's alone. */
void ioc_node_disk(uint32_t index);
/* Whether node `index`'s disk fails records (its error_ppm or error_ops not
 * the world's): an open must not meet it, so a member crashed under it is
 * started again only once the disk family has taken it out of the fault, at
 * its next tick. */
bool ioc_disk_fails(uint32_t index);
/* Member `index` is up: its node open, its replica attached. */
bool ioc_up(uint32_t index);
/* Member `index` is up, NORMAL, not failed, and owes nothing. */
bool ioc_available(uint32_t index);

struct ioc_family {
    const char *name;
    uint32_t flag;            /* Its profile flag; 0 for the base. */
    void (*configure)(void);  /* Before the world opens, after the base's
                                 draws, in table order: its own draws and
                                 ioc.faults. NULL: none. */
    uint32_t (*weight)(void); /* How likely its action is now; 0: nothing
                                 it can do. */
    void (*act)(void);        /* One action. */
    void (*tick)(void);       /* After every step's run, before the oracles:
                                 ends what has outlived its span. NULL:
                                 none. */
    void (*stop)(void);       /* End phase: undoes every fault it made.
                                 NULL: none. */
};

extern const struct ioc_family ioc_base, ioc_partitions, ioc_network, ioc_harsh,
    ioc_disks, ioc_damage, ioc_kernel;

#endif /* VSR_TEST_IOCLUSTER_H */
