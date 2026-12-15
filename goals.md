## split-docs: Make room in the design documents

**Problem.** `tools/docs check` runs at every delivery and refuses a document
over 40,960 bytes. `docs/design/testing.md`, `docs/design/io/overview.md`,
`docs/design/core/transition.md` and `docs/design/core/replication.md` are within
2 KB of that, and most goals below add to them. Goals built side by side would
each split them in their own way.

**Change.** Split those four by subject. Text moves and citations follow;
nothing else changes.

**Check.** `tools/docs check` passes, and each of the files that come out is
under 30 KB.

## late-votes: A vote sent before a crash never counts after it
After: split-docs

**Problem.** A committed write that a client was told is OK can be lost, with
never more than one member of three down, recovering or cut off at a time. The
test at the end of this goal shows it on the core of main. In short:

1. Member V votes for view 4. The vote is delayed in the network.
2. V crashes, loses its state, and recovers from the two others into view 0. It
   no longer knows that it voted.
3. The primary of view 0 commits a write with V's help and answers the client.
4. That primary is cut off. V's old vote reaches the primary of view 4, which
   starts with a log that lacks the write. Another write takes its place.

It happens under `VSR_REPLICATED`, where a restart loses unflushed state, and
under `VSR_DURABLE` when the crashed member lost its disk. With `VSR_DURABLE`
and intact disks the vote is on disk and the schedule ends safely.
`docs/design/model.md` allows delayed messages, so the core must handle it. Not
shown: whether the I/O host can deliver such a late message. Nothing found in
its links rules it out, as a node may have several links and HELLO carries no
incarnation.

**Change.** `receive_do_view_change` (`src/transition.c`) never asks which run
of the sender a vote comes from. Votes say so, and one from an earlier run
doesn't count. Two things make it harder than a comparison:
- `incarnation` is a random ID, so two of them have no order.
- With five members, the new primary may not be among those that V recovered
  from, and so may not know that V restarted. Another voter does, so votes must
  carry what their sender knows of the others.

The known remedy is a "crash vector": a counter per member, learned during
recovery and carried by view-change messages. An alternative is one more round
trip, in which the new primary confirms each vote with its sender before it
starts. Choose in the design, with the argument for five members written down.

Go through every other count of members in the core the same way: PREPARE_OK,
read confirmations, epoch promises (`src/epochs.c`) and checkpoint coverage
(`src/checkpoint.c`). Say for each why an answer from before a crash can't
count, or fix it.

**Does not change.** Quorum sizes, and recovery with at most `f` members down.

**Check.**
- The test below, for both modes, ending with a check that the eleventh write
  survives. Another with five members, in which the new primary never heard of V's
  restart.
- The seeded scheduler holds some view-change messages back until their sender has
  crashed and recovered. With the fix taken out, a stated number of seeds finds the
  loss.
- A view change still completes when every member has restarted once.

**Documents.** "Restart and persistence" and "Preparation and view change" in
`docs/protocol.md`, the message shapes, `VSR_IO_WIRE_VERSION`, and
`VSR_IO_STORE_FORMAT` if the fix stores anything. The project writes no compatibility code.

**The test.** It uses `tests/lib/memory_cluster`, the core alone, and chooses which
message arrives when. It aborts at its last request, in the harness's check that all
members executed the same history. To lose the disk under `VSR_DURABLE` the harness
needs a new ability: for the run behind this goal, `mem_store_crash` was changed to
set `store->durable = 0`, and the test was run with `DURABLE` set.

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

## backup-down: Keep replying while a member is down
After: split-docs

Closes `open/dead-backup-stops-apply`.

**Problem.** A NORMAL primary applies nothing until every other member has
been sent the current commitment (`commit_sent` in `vsr_protocol_poll`,
`src/protocol.c`). A dead member's SENDs complete RETRY, so once it is more
than `batch_entries` behind, the primary commits but never applies or replies
again. It happens with a dead backup, and after a failover, where the old
primary is the dead member.

**Change.** The wait exists for one case: a RECONFIGURE changes the membership
at once, so the old group's last commit must be issued first. Limit the wait to
that case. There too a dead member must not block, since replacing one is the
main reason to reconfigure: a lagging member gets a plain COMMIT, and the wait
ends for a member whose SEND is still outstanding after `retry_ns`
(`network_poll` sends nothing to a peer with a SEND outstanding). That member
learns the epoch from NEW_EPOCH.

**Does not change.** Quorums, wire format, and the order in which a boundary
and the old group's last commit are issued.

**Check.**
- `tests/regression/dead_backup_apply` passes and leaves `XFAIL_TESTS`.
- The primary dies, and the new one answers well over `batch_entries` requests
  while the old one stays down.
- A RECONFIGURE that replaces the dead member completes, with its SENDs ending
  RETRY, and with its SENDs never completing.
- One `tests/integration/engine` case with more than `batch_entries` requests
  while a node is down.
- The seeded scheduler completes all SENDs to a dead member RETRY.

**Documents.** The dead-backup sentence in `docs/design/model.md`.

## busy-loops: Report a timer only when it would do something
After: split-docs

Closes `open/recovery-deadline-spin`, `open/transfer-deadline-spin` and
`open/catchup-election-timeout`.

**Problem.** `vsr_transition_deadline` (`src/transition.c`) reports timers that
have expired and that nothing acts on. The host wakes at once, finds nothing to
do and repeats, using a full core until the wait ends. It happens while a first
STORE is outstanding, and during a state transfer longer than `retry_ns`.

**Change.** Report a timer exactly when the poll would act on it at that time:
- the round's `retry_at`, and the view round's `election_at`, only with the hard
  state stored and no active target;
- a discovery without a store (`uninitialized_hint`) needs no stored hard state;
- a server slot that waits for payload memory reports none.

Also, a catch-up that makes progress renews its election timer, and so does a
backup's transfer after START_VIEW. Today one slow replica interrupts a healthy
primary. Progress is a chunk taken, an entry applied, or a FETCH or INSTALL
still outstanding. `docs/vsr-api.md` then asks the host to end a FETCH whose
source died.

**Does not change.** When any other timer fires, or what it does.

**Check.**
- `tests/regression/held_store_deadline` passes and leaves `XFAIL_TESTS`. It also
  holds the STORE past `view_timeout_ns`.
- The same for a view change, a catch-up, an epoch discovery, a transfer longer
  than `retry_ns` and a warm-up longer than `view_timeout_ns`.
- A catch-up, and a backup's transfer, several times longer than
  `view_timeout_ns` leave the view alone. One whose source dies doesn't.
- After every consumed TIME the seeded scheduler checks that the reported
  deadline is later, or that the next step issues an operation or changes state.

## known-bugs: Fix the recorded bugs that stop a healthy replica
After: split-docs

**Problem.** Eight open records describe a replica that fails, or stops making
progress, with nothing wrong on its disk. All were found by reading:

| Record | Effect |
| --- | --- |
| `engine-refused-request-holds-admission` | malformed requests fill the client table, and new clients are refused until a restart |
| `store-versions-sized-like-op-ring` | many view changes without a checkpoint fail the replica |
| `store-base-merge-before-pack` | a client lookup during a restore is taken for damage |
| `client-load-checked-against-safe-commit` | the same, in another window |
| `store-restore-drops-admissions` | a restore forgets clients being admitted |
| `snapshot-drop-base-closes-under-cold-read` | a read can go through a reused file slot |
| `deferred-capture-stops-advertising` | a witness stops trimming, and its log fills |
| `witness-stale-remote-anchor` | the same, until the epoch changes |

**Change.** For each: a test that shows it, then the fix the record proposes. If
no schedule can reach one, delete the record and say why in the covering
document.

**Does not change.** The public contract.

**Check.** One test per record, failing before its fix.

## crash-safe-files: Files that a crash can't leave half made
After: split-docs

Closes `open/store-creation-not-crash-safe`,
`open/store-replicated-anchor-before-media` and
`open/store-short-superblock-write`.

**Problem.**
1. Creating the log isn't atomic. A crash in the middle leaves a log that no
   start accepts.
2. Nothing fsyncs the directory after the log is created. Until the first
   checkpoint's sync, a machine crash can lose the whole log, with every SYNC
   that had completed OK.
3. Under `VSR_REPLICATED` the core issues no SNAPSHOT_SYNC, so neither the
   clients file nor the application's image is flushed. The log may name a
   checkpoint whose files never reached the disk, after the old ones were
   deleted. A power cut soon after a checkpoint can do this on every node.
4. A superblock write that completes short is taken as complete.

**Change.**
- Create the log under a temporary name, flush it, rename it, fsync the
  directory, then report READY. A leftover temporary file is replaced.
- In both modes a checkpoint's clients file, its directory entry and the
  application's image are on media before its PUBLISH is written. The old ones,
  the application's included, are dropped only once the PUBLISH is on media. No
  commit waits for any of this.
- A short superblock write is a write error, as for records.
- The simulation loses unsynced creates, renames and unlinks at a crash.

**Does not change.** The log format, and that no `VSR_REPLICATED` commit waits for
a flush.

**Check.**
- Crash after each record the store and the snapshot module submit, and after
  each completion: the log is either absent or whole, and the checkpoint it names
  can be installed.
- A durable replica that crashes after its first OK SYNC and before any
  checkpoint recovers every synced entry.

**Documents.** `decisions/snapshot-sync-and-drop`, `decisions/recover-missing-log`,
the checkpoint part of `docs/vsr-api.md`.

## restart: Every crashed node can start again
After: late-votes, crash-safe-files

Closes `open/store-recovery-read-errors-as-damage` and
`open/store-stray-clients-files`.

**Rule.** A node that crashed starts again by itself, in both durability modes,
whatever the crash left on its disk. The modes differ only in what is promised
about data and in how many failures the group survives.

**Problem.** A log, clients file or application image that is damaged or missing
makes every later start fail. The replica ends FAILED until a person clears its
files.

**Change.** Under `VSR_START_RECOVER`, damage is treated like a lost disk: set the
log aside, report it in the status, start empty and recover from the peers. The
protocol already allows this for a missing store. It waits for `late-votes`,
since it makes losing a disk's state more common.
- *What is damage.* A failed checksum, a missing part, contradictory contents, or
  an INSTALL of the recovered checkpoint that ends `CORRUPT` or `NOT_FOUND`.
- *What is not.* A valid superblock that names another cluster, replica,
  durability mode, block size, segment size or format, or a log larger than the
  configured limits. The start is refused with its own error and the files stay
  where they are. Today recovery answers `CORRUPT` to a changed segment size, so
  without this rule a wrong option would throw away healthy logs.
- *Read errors.* `ENOMEM`, `EAGAIN`, `EMFILE` and `ENFILE` are retried without
  limit, for opening and creating too. `EIO` on the same range is damage after a
  stated number of tries.
- *Files set aside* are never deleted, as in a group of one they may be the only
  copy. Each gets a random suffix. The old log keeps its full size, so without
  room for a new one the replica waits, and its status names the files to move
  away.
- *Stray clients files* that no log or set-aside log needs are removed, which
  takes a directory listing in the executor.

**Does not change.** The log format.

**Check.**
- Damage each kind of file on one node, in both modes: it returns to NORMAL and
  the damaged log is still there. Twice in a row gives two set-aside logs.
- Change each option that shapes the log: the start is refused, and starting with
  the old option works.
- A group of one with a damaged log stays up in RECOVERING, files kept.
- A disk with no room for a second log: the replica waits, then starts once there
  is.

**Documents.** "Corruption fences the replica" in `docs/design/model.md`,
"Restart and persistence" in `docs/protocol.md`, the start table of
`docs/vsr-api.md`, and the decisions `durable-floor`, `base-files`,
`base-file-at-recovery`, `recover-missing-log` and `stray-store-files`.

## store-retry: The store waits for a full or failing disk
After: known-bugs, restart

Closes `open/store-slot-fail-transient-holds`, `open/store-growth-failure-fences`
and `open/store-continue-written-stops`.

**Rule.** Running out of something is normal. The replica stays up, does what it
still can, and carries on by itself once the shortage ends, with no restart.

**Problem.** Measured in the simulation with three nodes: when the disks are too
full for the log to grow, all three replicas end FAILED, in both modes. Freeing
the space changes nothing.

**Change.**
- *Writes.* A write or growth that fails is tried again with a delay: the same
  bytes to the same blocks, never while the first write is out.
- *Flushes.* A flush that succeeds after one that failed proves nothing about the
  earlier data, so that data is written again first. Today the memory ring may
  already have dropped it: it keeps only unwritten bytes. It must keep unflushed
  ones, and ask for a flush before it fills. A clients file whose sync failed is
  captured again.
- *The log's own limits.* A STORE waits only for something that frees without a
  later STORE, since later ones queue behind it. Log slots and index entries are
  freed by a checkpoint, which is itself STOREs. So the core stops taking new
  entries while there is still room for one checkpoint, and starts it. New
  clients get LIMIT when the client table is full.
- *Reads and checkpoints.* A cold read, a base load or a SNAPSHOT_SYNC that fails
  for a passing reason is retried, or the checkpoint is given up. None fails the
  replica.
- *Both modes hold back alike.* Under `VSR_REPLICATED` a STORE still completes before
  its write, but once `write_behind_bytes` are unwritten, further STOREs are held and
  the member takes no new write until the disk works. It never goes on from memory
  alone: that would let an outage of the whole group lose everything since the disks
  filled. One member with a full disk doesn't stop the others.
- `on_write_error` goes away, and with it the memory-only mode.

**Does not change.** `VSR_DURABLE` never acknowledges what isn't flushed. Damage
found while running still stops that replica; `restart` brings it back.

**Check.** The simulation first gains: disk faults for one node, a disk that hangs
for any time, and a failed flush after which a crash loses the data even if a
later flush succeeds. Today it keeps that data, so the second point would pass
untested. Then, for ENOSPC and EIO, in both modes, on one node and on all:
- no replica fails, and answers resume once the fault ends, with no restart;
- no operation that was answered is lost, also with a crash of one member after the
  fault;
- with every disk full, writes stop after about `write_behind_bytes` more per member,
  under `VSR_REPLICATED` too;
- the same during a checkpoint, with `max_entries` reached, and with a log that
  can't grow.

**Documents.** Decisions `tail-ring`, `blocks-never-rewritten`, `no-split-writes`,
`store-completes-before-write`, `freeing-floor` and `snapshot-sync-and-drop`; the
memory-only mode in `docs/design/io/store.md` and `store-format.md`; the table of
non-OK results in `docs/vsr-api.md`; `on_write_error` in `include/vsr-io.h`.

## storage-step-down: A node with a stuck disk lets others lead
After: late-votes, backup-down, busy-loops, store-retry

**Problem.** Measured in the simulation: when the primary's disk hangs, it keeps
sending heartbeats, so nobody takes over and the group answers nothing, with two
healthy nodes. From the code: a backup with a stuck disk refuses the next PREPARE
and then takes no input at all, its election timer runs out, and it raises its
view in memory. Once its disk heals, its first act is to remove a healthy primary.

**Change.**
- A primary that hasn't been able to store for about a view timeout stops acting
  as primary. Silence is always safe.
- A member that can't store neither starts a view change nor raises its view by a
  timeout. It drops PREPAREs it can't keep and goes on taking other messages.
- While fewer than a quorum can store, no member changes views over and over. Writes
  wait for the disks, and a request gets BUSY rather than no answer. Causal reads are
  still answered.
- With a hung disk, a replica still answers what it has in memory. Hot loads pass
  a hung cold read. `vsr_io_detach` stays `EBUSY` while the kernel holds a write,
  and the host may end the process.
- The status says that the replica is waiting, for what, and the errno.

**Does not change.** Which quorum commits, and what a vote needs to have stored.

**Check.** For a hang, ENOSPC and EIO, in both modes: on one backup the group keeps
answering; on the primary another takes over; on all nodes the view stays within
one of where it was, requests get BUSY, causal reads are answered, and writes resume
once the fault ends. A backup whose disk heals leaves the view alone.

**Documents.** The status in `docs/vsr-api.md` and `include/vsr.h`.

## engine-shortage: Keep running when the kernel refuses memory, files or network
After: store-retry

Closes `open/engine-submit-failure`, `open/uring-midbatch-flush-errors`,
`open/engine-file-slots-undercounted`, `open/engine-failed-slot-clear`,
`open/link-dial-no-entry-queue`, `open/link-connect-no-timeout`,
`open/link-accept-flood-orphans` and `open/engine-run-drops-elimit`.

**Problem.** Found by reading the code:
- A listener's ACCEPT that fails with ENOMEM, ENOBUFS or a network error makes
  `vsr_io_run` return. It stops every replica on the engine.
- A submission that the kernel refuses loses the records of the batch, or makes
  the executor's error permanent.
- Out of file slots, a replica can't open its log and fails.
- A dial into a network that drops packets can hang for about two minutes.

**Change.**
- Sort every errno the engine can get into three written lists: *shortage*, retried
  with a delay; *environment*, such as `EADDRINUSE` or `ENETDOWN`, retried and
  shown in the status; *programming error*, which alone stops the engine. This
  holds for setting up a listener too.
- `submit_and_wait` reports how many records it took, in order, and the rest is
  offered again. The ring, the simulation, the conformance tests and `vsr_io_run`
  change with it. That also settles a flush that fails in the middle of a batch.
- Each replica's log slot is set aside. A file slot whose clear failed is cleared
  again before it is reused.
- A dial has its own timeout. A dial that finds no link entry completes its waiting
  SENDs RETRY.
- ACCEPT isn't armed while no link entry is free.
- `vsr_io_run` gets a hook for refused events, so that a caller can answer LIMIT.

**Does not change.** A shortage in `vsr_io_init` is still returned to the caller.

**Check.** One test per line above. The faulty executor gains every errno of the
first two lists, for records and for the submission itself: the engine keeps
running, and the group answers again once the fault ends. Links come back within
the dial timeout plus the longest backoff.

**Documents.** `decisions/executor-contract-conformance`, the executor contract in
`include/vsr-io.h`.

## random-io: Random fault testing of the whole I/O stack
After: storage-step-down, engine-shortage

First half of `open/test-io-cluster-scheduler`. Closes
`open/store-status-durable-replicated`.

**Problem.** The core has a seeded scheduler that tries random schedules and checks
safety after every action. The engine, store, links and snapshots have only
scripted scenarios, so a bug that needs an unforeseen order of events goes unseen.

**Change.** A seeded program, `tests/fuzzy/iocluster`, over real engines in the
simulated world: three to five nodes, random requests, crashes and restarts,
partitions, disks that fill up, fail or hang and then recover, damaged files on at
most `f` members, kernel shortages, network faults and checkpoints. Draw the sizes
too, with commands from 64 bytes to one slab. Run both durability modes. Outages of
the whole group are drawn under `VSR_DURABLE` only. Under `VSR_REPLICATED` at most `f`
members are down or recovering at once, since such a group can't yet come back from
more; a later milestone adds that. One seed replays a run exactly.

The program lands first with the faults that pass. A seed that fails becomes an open
record with its replay command, and a change of its own.

**Check.** After every action:
- each command executes once, and all replicas agree at equal positions;
- what the simulated disk had flushed before a crash is recovered after it;
- a replica fails only with CORRUPT, after damage was drawn for its files, and no
  engine stops.

Once faults stop, every crashed node catches up and requests are answered. They are
also answered with one member still down, once the others are NORMAL.

It runs in `make check` with a few seeds. With any one of these bugs put back, 1,000
seeds find it: the dead-backup wait, the unsynced directory, the missing rewrite after
a failed flush, the fatal ACCEPT. The pull request names the seeds.

## random-io-clients: Random testing with real clients
After: random-io

Closes `open/decide-route-compares-older-entry`.

**Problem.** The client library (`vsr-client.h`) has never run against real engines.

**Change.** Extend `iocluster` with client nodes built on `vsr-client.h` over the
key-value application of `examples/kv.c`, clients that crash with and without their
saved state, and linearizable and causal reads.

**Check.** What the clients saw is checked key by key against a simple model of the
store, with a stated bound on open requests: every history is linearizable, and each
request executes at most once across retries, redirects and client restarts. It runs in `make check` with a few seeds.

## random-io-members: Random testing with membership changes
After: random-io-clients

Closes `open/test-io-cluster-scheduler` and `open/epoch-fence-stranded-by-normal`.

**Problem.** Nothing random changes the membership over the I/O stack.

**Change.** `iocluster` draws learners, joins, removals, and the replacement of a dead
member, at any point of the other faults.

**Check.** The checks of the two goals above hold across membership changes, and
every member of the final group ends in its epoch.
