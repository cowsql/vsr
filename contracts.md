# random-io: shapes the changes share

Binding while the goal runs; they never land as documents. The design is
`docs/design/iocluster.md` on the goal's branch; this file holds only the
names and signatures that several changes build on. A change may add to these;
renaming or changing the meaning of one is a question to the goal first.

## 1. `tests/fuzzy/iocluster.h` (made by the base change)

The program is one `main` in `tests/fuzzy/iocluster.c`, which also holds the
base family, the configuration, the oracles and the end phase. Each other
family of faults lives in its own file, `tests/fuzzy/iocluster_<name>.c`,
compiled into the same program, and is one line of the family table in
`iocluster.c`. The header declares every family's object from the start, so
that a family's change adds its file, its table line and its `Makefile.am`
source, and nothing else to shared code.

As built (base, bb87a78): the header also holds `ioc_member.owed_at` and
`.recovering`, `struct ioc_sizes`, `ioc_run`'s `clients`, `sizes`, `step`,
`crashes`, `restarts` and `answers`, `IOC_CLIENTS`, `ioc_header()`,
`ioc_up()` and `ioc_available()`. Families may use them; the header on g is
the reference where it and the block below differ.

```c
#include "lib/io_world.h"
#include "lib/random.h"

enum ioc_flag {
    IOC_WARM = 1u,       /* base */
    IOC_EXTREMES = 2u,   /* sizes change: edits the base's configuration */
    IOC_PARTITIONS = 4u, /* iocluster_network.c */
    IOC_HARSH = 8u,      /* iocluster_harsh.c */
    IOC_DISKS = 16u,     /* iocluster_disks.c */
    IOC_NETWORK = 128u,  /* iocluster_network.c */
    IOC_DAMAGE = 512u,   /* iocluster_damage.c */
    IOC_KERNEL = 1024u   /* iocluster_kernel.c */
};                       /* 32, 64, 256: kept for later goals; refused. */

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
    struct vsr_sim_disk_faults disk; /* The node's own disk faults: the
                               world's (ioc.faults.disk) at open; the disk
                               family owns capacity_bytes, error_ppm,
                               error_ops and enospc_ppm, the damage family
                               bitrot_ppm. Applied by ioc_node_disk. */
};

struct ioc_run {
    uint64_t seed;
    uint32_t profile;
    uint32_t steps;
    bool trace;
    uint32_t durability; /* VSR_DURABLE or VSR_REPLICATED */
    uint32_t members;    /* 3..5 */
    uint32_t f;          /* 2 with five members, else 1 */
    struct test_random random; /* Stream 55, seeded with `seed`. */
    struct vsr_sim_faults faults; /* The world's at open: the base's draws,
                                     then each set family's configure. */
    struct iow_group group;
    struct ioc_member member[IOW_NODES]; /* Index i is node i, replica i+1. */
    bool ending; /* The end phase has begun: nothing draws a fault. */
    /* Set by the damage family's configure (683, on g): ioc_restart calls
     * it between iow_restart and the attach. NULL: none. */
    void (*restarting)(uint32_t index);
};

extern struct ioc_run ioc;

/* A choice in [0, bound) from the run's stream; 0 when bound is 0. */
uint32_t ioc_draw(uint32_t bound);
/* One line of the action trace, printed only under `trace`, after the
 * world's time. */
void ioc_trace(const char *format, ...);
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
/* Whether the disk family now fails node `index`'s disk (on g): the base
 * leaves a failed replica down while it does, and restarts it later. */
bool ioc_disk_fails(uint32_t index);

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

extern const struct ioc_family ioc_base, ioc_partitions, ioc_network,
    ioc_harsh, ioc_disks, ioc_damage, ioc_kernel;
```

Rules every family keeps:

- Its hooks are called only when its flag is in the profile, so its draws,
  of `ioc_draw` or of the world (`vsr_sim_random`, faults it sets), happen
  only then (iocluster.md invariant 2).
- It draws nothing once `ioc.ending` is set; `stop` leaves no fault behind.
- It crashes only through `ioc_crash`, after `ioc_may_lose`, and marks damage
  through `ioc_mark_damage` before making it.

## 2. `tests/lib/io_world` additions (made by the io_world sizes change)

```c
/* As iow_open_sim, with the world's block size (a power of two from 512 to
 * 4096) in place of 512. */
void iow_open_sim_sized(uint32_t nodes, uint64_t seed,
                        const struct vsr_sim_faults *faults,
                        uint32_t block_bytes);
/* The largest command a request may carry with the world's current
 * io_limits.slab_bytes, block size and limits, and in *message_bytes the
 * message_bytes that it needs; changes nothing. */
uint32_t iow_largest_command(uint32_t *message_bytes);
```

- `IOW_COMMAND_MAX` becomes 65536: `iow.request_bytes` may be up to it and
  up to the limits' `command_bytes`.
- A command's bytes after its 8-byte number are a pattern that depends on
  its client and number; per-lease memory does not grow with
  `IOW_COMMAND_MAX`.
