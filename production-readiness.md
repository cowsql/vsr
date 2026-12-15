# Production readiness

Facts are from main at 96b85d2. The core there is the same as at 3085ea5, where the measurements were made.

## What this is for

vsr implements the whole protocol, but:
- a write that a client was told is committed can be lost;
- a three-node group can stop answering for good with one node down, or with full disks;
- a node can refuse to start after a crash;
- the I/O stack has never been tested under random faults.

Two rules of the owner guide every goal:

1. **Every crashed node can start again**, in both durability modes, whatever the crash left on disk. The modes differ only in what they promise about data and in how many failures a group survives.
2. **Running out of a resource is normal.** On a shortage of memory, disk or network, a node stays up, does what it can, and carries on by itself once the shortage ends.

A second milestone follows, for a `VSR_REPLICATED` group whose nodes were all down at once. Until then such a group stays down, as it does today: in a simulated group of three, restarting two or three members at once left it stuck after 60 s with every disk intact, while `VSR_DURABLE` came back each time. No goal here builds that.

## Order

| Step | Goals, side by side |
| --- | --- |
| 1 | `split-docs` |
| 2 | `late-votes`, `backup-down`, `busy-loops`, `known-bugs`, `crash-safe-files` |
| 3 | `restart` |
| 4 | `store-retry` |
| 5 | `storage-step-down`, `engine-shortage` |
| 6 | `random-io`, then `random-io-clients`, then `random-io-members` |

`late-votes` is the most serious. `restart` waits for it, because treating a damaged disk as a lost one makes that case more common.

## What changes in the contract

- Damage found at start no longer fails the replica. A wrong option still refuses the start, with an error of its own.
- The store option `on_write_error` goes away.
- The status reports a replica that waits for a resource.
- The application's image is synced in `VSR_REPLICATED` too, without delaying commits.
- The executor reports how many records it took.
- View-change messages say which run of the sender they come from, so the wire version rises. The log format's rises if that fix stores anything. The project writes no compatibility code: a group is upgraded all at once, and a log of the old format refuses to start and is left in place.

## Settled by the owner

- **The receive stall.** Main fixed it on 2026-12-15 with one pool slab per lease (`decisions/lease-slabs`). That stays for now, so no goal changes the pool.
- **Full disks.** Writes stop until there is room, in both modes. A `VSR_REPLICATED` group doesn't go on from memory alone.

## Not included

TLS or any built-in authentication, planned primary handoff, retiring client records, SQLite tuning, and the remaining open records.

## Notes for the builders

Several goals reverse or amend recorded decisions, named below. Where a problem was found only by reading the code, write the failing test first; if the case can't be reached, say so instead of building the fix.

**late-votes**
- The schedule: V votes for view 4 and the vote is delayed. V crashes, loses its state, and recovers from the two others into view 0. The primary of view 0 commits a write with V's help and answers the client. That primary is cut off. V's old vote reaches the primary of view 4, which starts with a log that lacks the write, and another write takes its place.
- With `VSR_DURABLE` and intact disks the vote is on disk and the schedule ends safely.
- `docs/design/model.md` allows delayed messages, so the core must handle it. Not shown: whether the I/O host can deliver such a late message. Nothing found in its links rules it out, as a node may have several links and HELLO carries no incarnation.
- A crash vector is a counter per member, learned during recovery and carried by view-change messages. Write down the argument for five members, whichever fix is chosen.
- Quorum sizes don't change. Documents: "Restart and persistence" and "Preparation and view change" in `docs/protocol.md`, the message shapes, `VSR_IO_WIRE_VERSION`, and `VSR_IO_STORE_FORMAT` if the fix stores anything.

**backup-down**
- `network_poll` sends nothing to a peer with a SEND outstanding, so a plain COMMIT can't reach one. Such a member learns the epoch from NEW_EPOCH.
- The order in which a boundary and the old group's last commit are issued doesn't change, nor does the wire format.
- The seeded scheduler should complete all SENDs to a dead member RETRY. Documents: the dead-backup sentence in `docs/design/model.md`.

**busy-loops**
- The round's `retry_at` and the view round's `election_at` count only with the hard state stored and no active target. A discovery without a store (`uninitialized_hint`) needs no stored hard state. A server slot that waits for payload memory reports none.
- Progress is a chunk taken, an entry applied, or a FETCH or INSTALL still outstanding. `docs/vsr-api.md` then asks the host to end a FETCH whose source died.
- The scheduler's check after every consumed TIME: the reported deadline is later, or the next step issues an operation or changes state.

**crash-safe-files**
- Under `VSR_REPLICATED` the core issues no SNAPSHOT_SYNC. The log may name a checkpoint whose files never reached the disk, after the old ones were deleted, and a power cut soon after a checkpoint can do this on every node.
- A leftover temporary log is replaced. The log format doesn't change. Documents: `decisions/snapshot-sync-and-drop`, `decisions/recover-missing-log`, the checkpoint part of `docs/vsr-api.md`.

**restart**
- Damage is a failed checksum, a missing part, contradictory contents, or an INSTALL of the recovered checkpoint that ends `CORRUPT` or `NOT_FOUND`.
- The old log keeps its full size, so a disk sized for one log has no room for a second. Retries cover opening and creating files too.
- Removing stray clients files takes a directory listing in the executor. Those a set-aside log needs stay.
- Documents: "corruption fences the replica" in `docs/design/model.md`, "Restart and persistence" in `docs/protocol.md`, the start table of `docs/vsr-api.md`, and the decisions `durable-floor`, `base-files`, `base-file-at-recovery`, `recover-missing-log` and `stray-store-files`.

**store-retry**
- A flush that succeeds after one that failed proves nothing about the earlier data. The memory ring keeps only unwritten bytes today, so it must keep unflushed ones and ask for a flush before it fills. A write is never repeated while the first is out. A clients file whose sync failed is captured again.
- Later STOREs queue behind a held one, and log slots and index entries are freed by a checkpoint, which is itself STOREs. Waiting for them would never end, hence the room kept for one checkpoint.
- Under `VSR_REPLICATED` a STORE still completes before its write. With every disk full, writes stop after about `write_behind_bytes` more per member. One member with a full disk doesn't stop the others.
- In the simulation a failed FSYNC leaves the data to the next one (`finish_fsync`, `src/sim/disk.c`), so a test of the rewrite would pass without the fix until that changes.
- `VSR_DURABLE` never acknowledges what isn't flushed. Damage found while running still stops that replica, and `restart` brings it back.
- Documents: the decisions `tail-ring`, `blocks-never-rewritten`, `no-split-writes`, `store-completes-before-write`, `freeing-floor` and `snapshot-sync-and-drop`; the memory-only mode in `docs/design/io/store.md` and `store-format.md`; the table of non-OK results in `docs/vsr-api.md`; `include/vsr-io.h`.

**storage-step-down**
- A primary may fall silent at any moment; that is always safe. What a vote needs to have stored doesn't change.
- Today a backup whose cache holds only unstored entries answers the next PREPARE `VSR_AGAIN`, which blocks every message behind it.
- `vsr_io_detach` stays `EBUSY` while the kernel holds a write, and the host may end the process. Documents: the status in `docs/vsr-api.md` and `include/vsr.h`.

**engine-shortage**
- Listeners are set up by the first prepared batch, not by `vsr_io_init`, so there is no caller to return an error to. A shortage inside `vsr_io_init` is still returned.
- The ring, the simulation, the conformance tests and `vsr_io_run` change with the executor's contract. Documents: `decisions/executor-contract-conformance`, `include/vsr-io.h`.

**random-io**
- Outages of the whole group are drawn under `VSR_DURABLE` only. Commands go from 64 bytes to one slab. The pull request names the seeds that find each bug put back.

## The test for late-votes

It uses `tests/lib/memory_cluster`, the core alone, and chooses which message arrives when. It aborts at its last request, in the harness's check that all members executed the same history. End it with a check that the eleventh write survives.

| Mode | What the crash loses | Result on today's core |
| --- | --- | --- |
| `VSR_REPLICATED` | unflushed state | the answered write is lost |
| `VSR_DURABLE` (run with `DURABLE` set) | the disk | the answered write is lost |
| `VSR_DURABLE` | nothing | safe: the group moves to view 5, and the test stops at its own check that a recovered member is in view 0 |

The harness can't yet lose a synced store. For the second row `mem_store_crash` was changed to set `store->durable = 0`.

```c
/* A DO_VIEW_CHANGE sent before a crash must not count after its sender has
 * recovered into an older view. Three members, f = 1, never more than one of
 * them down, recovering or unreachable at a time. Messages are only delayed
 * or lost. */
#include "config.h"

#include "lib/check.h"
#include "lib/memory_cluster.h"

#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* OLD is the primary of view 0, NEW the primary of view 4. */
enum { OLD, NEW, VOTER, N };

static struct mem_cluster *cluster;
static struct mem_node *nodes[N];
static uint64_t now;
static bool release_call;  /* NEW's view-4 call reaches VOTER. */
static bool release_votes; /* Every delayed view-4 message arrives. */
static bool hide_commit;   /* NEW and VOTER miss OLD's newest commitment. */
static bool cut_old;

static struct vsr_status status(int i)
{
    struct vsr_status s;
    vsr_get_status(mem_node_core(nodes[i]), &s);
    return s;
}

static void show(const char *what)
{
    static const char *const names[N] = {"OLD", "NEW", "VOTER"};
    printf("%-50s", what);
    for (int i = 0; i < N; i++) {
        struct vsr_status s = status(i);
        printf(" | %s state %u view %" PRIu64 " committed %" PRIu64, names[i],
               (unsigned)s.state, s.view, s.committed);
    }
    printf("\n");
    fflush(stdout);
}

/* 1 deliver, 0 keep in the network, -1 lose. */
static int rule(const struct vsr_message *m, uint64_t to)
{
    if (cut_old && (m->from == 1 || to == 1))
        return -1;
    if (m->view >= 1 && m->view <= 3)
        return -1;
    if (m->view == 4 && !release_votes)
        return release_call && to == 3 && m->from == 2 &&
               m->type == VSR_MSG_START_VIEW_CHANGE;
    if (hide_commit && m->from == 1 &&
        (m->type == VSR_MSG_PREPARE || m->type == VSR_MSG_COMMIT)) {
        if (to == 2)
            return -1;
        if (m->type == VSR_MSG_COMMIT && m->number >= 11)
            return -1;
        if (m->type == VSR_MSG_PREPARE &&
            ((const struct vsr_prepare *)m->body)->committed >= 11)
            return -1;
    }
    return 1;
}

static void pump(void)
{
    for (size_t turn = 0; turn < 200000; turn++) {
        bool progress = false;
        for (int i = 0; i < N; i++) {
            const struct mem_step s = mem_node_event(nodes[i], NULL);
            if (s.emitted || (s.flags & VSR_UPDATE_MORE))
                progress = true;
            for (size_t j = 0; j < mem_node_effects(nodes[i]); j++) {
                if (mem_node_complete(nodes[i], j, VSR_IO_OK)) {
                    progress = true;
                    break;
                }
            }
        }
        for (size_t i = 0; i < mem_cluster_messages(cluster); i++) {
            uint64_t to;
            const struct vsr_message *m = mem_cluster_message(cluster, i, &to);
            int r = rule(m, to);
            if (r == 0)
                continue;
            if (r < 0) {
                mem_cluster_drop(cluster, i);
                progress = true;
                break;
            }
            if (mem_cluster_deliver(cluster, i)) {
                progress = true;
                break;
            }
        }
        mem_cluster_check(cluster);
        if (!progress)
            return;
    }
    CHECK(false);
}

static void tick(int i)
{
    for (int k = 0; k < 1000; k++)
        if (mem_node_time(nodes[i], now).consumed == 1)
            return;
    CHECK(false);
}

static void run(int count, int only)
{
    for (int k = 0; k < count; k++) {
        now++;
        for (int i = 0; i < N; i++)
            if (only < 0 || only == i)
                tick(i);
        pump();
    }
}

static bool request(int at, uint64_t client, uint64_t number, const char *text)
{
    struct vsr_span span = {text, strlen(text)};
    struct vsr_blob body = {&span, span.size, 1, 0};
    uint64_t route = client * 1000 + number;
    struct vsr_request rq = {
        {{client, 1}, number}, 0, VSR_REQUEST_COMMAND, 0, &body};
    struct vsr_event event = {VSR_EVENT_REQUEST, 0, route, &rq, 1};
    (void)mem_node_event(nodes[at], &event);
    pump();
    run(4, -1);
    for (size_t i = mem_node_replies(nodes[at]); i > 0; i--) {
        uint64_t answered;
        const struct vsr_reply *reply =
            mem_node_reply(nodes[at], i - 1, &answered);
        if (answered == route)
            return reply->status == VSR_REPLY_OK;
    }
    return false;
}

static void crash_and_recover(int i, uint64_t incarnation)
{
    mem_node_crash(nodes[i]);
    CHECK(mem_node_restart(nodes[i], (struct vsr_id){incarnation, 1}) ==
          VSR_OK);
    tick(i);
    pump();
    for (int k = 0; k < 60 && status(i).state != VSR_STATE_NORMAL; k++)
        run(1, -1);
    show("  after the crash");
    CHECK(status(i).state == VSR_STATE_NORMAL);
    CHECK(status(i).view == 0);
}

int main(void)
{
    const struct vsr_member members[N] = {{1, VSR_MEMBER_FULL, 0},
                                          {2, VSR_MEMBER_FULL, 0},
                                          {3, VSR_MEMBER_FULL, 0}};
    const struct vsr_membership membership = {0, members, N, 1};
    cluster = mem_cluster_create();
    for (int i = 0; i < N; i++) {
        struct vsr_options o = mem_options((uint64_t)i + 1, &membership);
        o.durability = getenv("DURABLE") ? VSR_DURABLE : VSR_REPLICATED;
        nodes[i] = mem_cluster_add(cluster, &o);
    }
    for (int i = 0; i < N; i++)
        tick(i);
    pump();
    for (uint64_t k = 1; k <= 10; k++)
        CHECK(request(OLD, 50, k, "first"));
    run(12, -1);
    show("ten writes answered");

    for (int k = 0; k < 600 && status(NEW).view < 4; k++)
        run(1, NEW);
    show("NEW timed out into view 4, its call is delayed");
    crash_and_recover(NEW, 900);

    release_call = true;
    pump();
    release_call = false;
    CHECK(status(VOTER).view == 4);
    show("VOTER got the call and voted, the vote is delayed");
    crash_and_recover(VOTER, 901);

    hide_commit = true;
    CHECK(request(OLD, 60, 1, "PRECIOUS"));
    show("the eleventh write is answered OK");

    cut_old = true;
    release_votes = true;
    pump();
    for (int k = 0; k < 200 && !(status(NEW).state == VSR_STATE_NORMAL &&
                                 status(NEW).view >= 4);
         k++)
        run(1, NEW);
    show("OLD is cut off, the delayed vote arrives");
    (void)request(NEW, 70, 1, "OTHER"); /* Aborts in the history check. */
    show("another client writes");
    mem_cluster_destroy(cluster);
    return 0;
}
```
