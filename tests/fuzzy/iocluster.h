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
 * - It crashes only through ioc_crash, after ioc_may_lose or ioc_may_owe, and
 *   marks damage through ioc_mark_damage before making it.
 * - It starts again no replica that ioc_gone names.
 */

#include "lib/io_world.h"
#include "lib/random.h"

#include <stdbool.h>
#include <stdint.h>

enum ioc_flag {
    IOC_WARM = 1u,        /* base */
    IOC_EXTREMES = 2u,    /* sizes change: edits the base's configuration */
    IOC_PARTITIONS = 4u,  /* iocluster_network.c */
    IOC_HARSH = 8u,       /* iocluster_harsh.c */
    IOC_DISKS = 16u,      /* iocluster_disks.c */
    IOC_MEMBERSHIP = 32u, /* iocluster_members.c */
    IOC_NETWORK = 128u,   /* iocluster_network.c */
    IOC_LIBRARY = 256u,   /* iocluster_clients.c */
    IOC_DAMAGE = 512u,    /* iocluster_damage.c */
    IOC_KERNEL = 1024u    /* iocluster_kernel.c */
}; /* 64: not used, and refused. */

/* The base's clients, iow_client(1) to iow_client(IOC_CLIENTS), and those of
 * flag 256's lanes, the next IOC_INCARNATIONS. The store's max_clients is
 * IOC_CLIENTS, plus those under that flag, plus flag 32's one. */
#define IOC_CLIENTS 8u
#define IOC_INCARNATIONS 16u
/* Flag 256: the most operations its history holds open at once, a request per
 * lane (6), a read per program (3) and the requests abandoned by crashes
 * without saved state (3). */
#define IOC_OPEN_MAX 12u
#define IOC_ABANDONED 3u

/* Flag 32 (docs/design/iocluster-members.md): the world's nodes, the replicas
 * one node holds in a run, one after the other, and the client that sends the
 * RECONFIGUREs, iow_client(IOC_ADMIN), after every other one. */
#define IOC_NODES 7u
#define IOC_GENERATIONS 4u
#define IOC_ADMIN (IOC_CLIENTS + IOC_INCARNATIONS + 1u)

/* A membership with its epoch, every member full, in increasing id order. */
struct ioc_configuration {
    uint64_t epoch;
    uint32_t count; /* 0: none. */
    uint32_t f;
    struct vsr_member members[IOW_MEMBERS];
};

/* A node, and the replica it holds, if any: the "member" of the trace and of
 * the functions below is the node, by its index. */
struct ioc_member {
    struct iow_app *app;    /* Its node's application, app->node the node; set
                               as soon as the world is open, and kept while
                               down and while the node holds no replica. */
    uint64_t replica;       /* The id of the replica the node holds; 0 when it
                               holds none, and then only `disk` below is set. */
    bool down;              /* Crashed and not started again. */
    bool owes;              /* Owes a recovery from its peers
                               (iocluster.md "Failure budget"). */
    bool named;             /* A proposal has named it, or it is of the first
                               group; false: a learner. */
    bool dead;              /* Killed by flag 32: down, and not started again
                               before the end phase. */
    bool damaged;           /* Damage drawn since its last start: I3 and I4
                               relaxed for it. */
    bool ready_once;        /* Its store has been READY at least once. */
    uint64_t durable_floor; /* I3: the highest store `durable` read at any
                               crash since its last damage. */
    uint32_t owed_at;       /* Its node's incarnation when it last came to owe
                               or had damage drawn: `owes` and `damaged` end
                               at NORMAL in a later one, and `owes` also once a
                               learner has settled it. */
    bool recovering;        /* I3 waits for the READY of this start. */
    uint64_t epoch;         /* I11: the epoch it last reported since its last
                               start. */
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

/* What flag 256's programs did, for the run's last line. */
struct ioc_library {
    uint64_t answers;      /* Requests answered, each once. */
    uint64_t abandoned;    /* Requests a crash without saved state left open. */
    uint64_t linearizable; /* Reads answered, of each kind. */
    uint64_t causal;
    uint64_t resumed; /* Program restarts with saved state. */
    uint64_t renewed; /* Program restarts without. */
    /* With flag 32: the NEW_EPOCH replies that moved a lane on, settled a
     * query and dropped a read, and the memberships the programs were told. */
    uint64_t new_epoch_lanes;
    uint64_t new_epoch_queries;
    uint64_t new_epoch_reads;
    uint64_t learned;
};

/* What flag 32 did, for the run's last line. */
struct ioc_changes {
    uint32_t joined; /* Learners started. */
    uint32_t added;  /* Proposals of each kind. */
    uint32_t removed;
    uint32_t replaced;
    uint32_t died;
    uint32_t cleared;
};

struct ioc_run {
    uint64_t seed;
    uint32_t profile;
    uint32_t steps;
    bool trace;
    uint32_t durability;          /* VSR_DURABLE or VSR_REPLICATED */
    uint32_t members;             /* 3..5: the group the run starts with,
                                     replicas 1 to members on the first nodes */
    uint32_t f;                   /* Its f: 2 with five members, else 1 */
    uint32_t nodes;               /* The world's: IOC_NODES under flag 32,
                                     else equal to members */
    struct test_random random;    /* Stream 55, seeded with `seed`. */
    struct vsr_sim_faults faults; /* The world's at open: the base's draws,
                                     then each set family's configure. */
    struct iow_group group;       /* Every node's application, in order. */
    struct ioc_member member[IOW_NODES]; /* Index i is node i. */
    bool ending; /* The end phase has begun: nothing draws a fault. */
    /* Added to contracts.md's: */
    uint32_t clients; /* 1..IOC_CLIENTS */
    struct ioc_sizes sizes;
    uint32_t step;     /* The action under way, from 0. */
    uint64_t crashes;  /* ioc_crash calls. */
    uint64_t restarts; /* ioc_restart calls. */
    uint64_t answers;  /* The base's requests answered as executed. */
    struct ioc_library library;
    struct ioc_changes changes;
    /* The configurations in force (iocluster-members.md): the latest known to
     * be committed, in every profile; the RECONFIGURE under way; and the one
     * before `known` until the handoff is done. */
    struct ioc_configuration known, proposed, previous;
    /* Called by ioc_restart between iow_restart and the attach, when set
     * (by a family's configure): the damage family removes files there. */
    void (*restarting)(uint32_t index);
};

extern struct ioc_run ioc;

/* The group's history, NULL before the first op. */
const struct iow_history *ioc_history(void);
/* A choice in [0, bound) from the run's stream; 0 when bound is 0. */
uint32_t ioc_draw(uint32_t bound);
/* One line of the action trace, printed only under `trace`, after the
 * world's time. */
void ioc_trace(const char *format, ...) __attribute__((format(printf, 1, 2)));
/* Appends one line to the run's header, printed before the run acts and
 * again when it fails in campaign mode; a family's configure may call it. */
void ioc_header(const char *format, ...) __attribute__((format(printf, 1, 2)));
/* The node of replica `replica`, at least 1: (replica - 1) % ioc.nodes, so that
 * an id above the nodes' comes to a node that another replica left. */
uint32_t ioc_index(uint64_t replica);
/* Whether the node of `replica` holds that very replica, up or down; false for
 * VSR_NO_REPLICA. */
bool ioc_holds(uint64_t replica);
/* The indices of the nodes that hold a replica, up or down, in order, in `out`
 * (IOW_NODES of them at most); returns how many. */
uint32_t ioc_holders(uint32_t *out);
bool ioc_names(const struct ioc_configuration *c, uint64_t replica);
/* `c` as the core and io_world take it, its members borrowed from `c`. */
struct vsr_membership ioc_membership(const struct ioc_configuration *c);
/* Whether a configuration in force names the replica. */
bool ioc_in_force(uint64_t replica);
/* `next`, of the epoch after `known`, is proposed from now on. */
void ioc_propose(const struct ioc_configuration *next);
/* The proposal is known to be committed: it is `known`, and what was known
 * stays in force as `previous`. */
void ioc_commit(void);
/* I11 for a membership seen in a status or a reply. One of the proposal's
 * epoch shows that it is committed. */
void ioc_check_membership(const struct vsr_membership *seen);
/* Whether the budget holds if the replicas of these nodes owed too. */
bool ioc_may_owe(uint32_t nodes);
/* Whether a crash now leaves member `index` without durable state: under
 * VSR_REPLICATED, before its store was READY, and while nothing in it is
 * durable yet. */
bool ioc_forgets(uint32_t index);
/* Whether member `index` is up and its store's latest hard state records that it
 * owes a recovery. */
bool ioc_records_debt(uint32_t index);
/* Whether nobody starts the node's replica again: it is dead, or removed and
 * owes a recovery, for which no group is left. */
bool ioc_gone(uint32_t index);
/* Whether member `index` may now be crashed (damage false) or have damage
 * drawn on it (damage true) within the budget; a node that holds no replica
 * never. */
bool ioc_may_lose(uint32_t index, bool damage);
/* Reads the store's `durable` into the floor when attached, sets what the
 * member owes, crashes its node (iow_crash). */
void ioc_crash(uint32_t index);
/* iow_restart, then attaches ioc.member[index].replica again with
 * VSR_START_RECOVER, the run's options and `known` as its seed; draws whether
 * it fetches over a caller stream. */
void ioc_restart(uint32_t index);
/* Ends the replica of node `index`, which no configuration in force names:
 * the node crashes, if it is up, and starts again with no replica. Its files
 * stay. */
void ioc_clear(uint32_t index);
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
/* Whether node `index`'s disk is full or fails: its capacity or its errors
 * are not the world's. A hang isn't seen here: a crash ends one. */
bool ioc_disk_faulted(uint32_t index);
/* Member `index` is up: its node open, its replica attached. False for a node
 * that holds no replica. */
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
    void (*cleared)(uint32_t index); /* The node's replica is gone for good:
                                        drops what it keeps about it. NULL:
                                        nothing. */
    /* Hooks of a family that runs clients of its own, NULL in the others. */
    void (*open)(void);  /* The world is open and no member attached: the
                            world's fields it needs. */
    void (*drive)(void); /* Moves its clients on. Called between the world's
                            rounds, in every step's span and every wait for
                            answers. */
    /* Offered each reply before the base; true when it is its own. Runs
     * inside the world's calls, so it only notes the reply. */
    bool (*reply)(struct iow_app *app, uint64_t route,
                  const struct vsr_reply *reply);
    void (*demand)(void);  /* I6 begins: sets what its clients still ask. */
    bool (*settled)(void); /* Whether all of that is answered. */
    void (*finish)(void);  /* Once, after the last I6: its last oracles. */
    void (*dump)(void);    /* Prints its clients when a wait failed. */
};

extern const struct ioc_family ioc_base, ioc_partitions, ioc_network, ioc_harsh,
    ioc_disks, ioc_damage, ioc_kernel, ioc_members, ioc_clients;

/* The examples of iocluster-members.md "Failure budget", checked without a
 * world. Leaves `ioc` zeroed. */
void ioc_members_examples(void);
/* Who is told the membership (iocluster.md "Clients"), checked without a world:
 * one program that follows the group by a reply, one that can't. Leaves `ioc`
 * zeroed. */
void ioc_clients_examples(void);

#endif /* VSR_TEST_IOCLUSTER_H */
