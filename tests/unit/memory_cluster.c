/* fork, pipe, dup2 and waitpid under -std=c11. */
#define _POSIX_C_SOURCE 200809L

#include "config.h"

#include "lib/check.h"
#include "lib/memory_cluster.h"

#include <signal.h>
#include <stdint.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

/* Oracle H10's comparison of the applied positions (docs/design/harnesses.md).
 *
 * Found by the seeded scheduler, which runs an effect and completes it in
 * separate actions: a SNAPSHOT_INSTALL that has run leaves the application
 * behind what its replica still reports, until the replica learns of it.
 *
 * Member L misses the RECONFIGURE that begins epoch 1, so it installs the epoch
 * from scratch: no member has a checkpoint, and the install takes L's
 * application from LAST back to 0.
 *
 * - install_takes_back runs the install, checks, completes it and checks again.
 * - Every other test has a core report an applied position that its host's
 *   application never reached, by completing an APPLY that never ran, and
 *   expects the refusal: in normal work, while an install is outstanding that
 *   hasn't run or has failed, on one member while another's install has run,
 *   and after an install that completed or that a crash ended.
 *
 * A refusal aborts, so a child process runs the check. */

enum { NODES = 3, LAST = 4 };
enum { P, N, L }; /* P leads view 0 of both epochs. */

static struct {
    struct mem_cluster *cluster;
    struct mem_node *nodes[NODES];
    uint64_t now;
    uint64_t client; /* The last one that sent its only request. */
    bool cut;        /* No message reaches or leaves L. */
    uint32_t
        held[NODES]; /* Operations of this type don't complete; 0: all do. */
} g;

static const struct vsr_member members[NODES] = {
    {1, VSR_MEMBER_FULL, 0}, {2, VSR_MEMBER_FULL, 0}, {3, VSR_MEMBER_FULL, 0}};

static struct vsr_status status(uint32_t i)
{
    struct vsr_status s;
    vsr_get_status(mem_node_core(g.nodes[i]), &s);
    CHECK(s.failure.code == VSR_FAILURE_NONE);
    return s;
}

static size_t find(uint32_t i, uint32_t type)
{
    for (size_t k = 0; k < mem_node_effects(g.nodes[i]); k++)
        if (mem_node_effect(g.nodes[i], k)->type == type)
            return k;
    return SIZE_MAX;
}

static bool deliver(size_t index)
{
    uint64_t to;
    const struct vsr_message *m = mem_cluster_message(g.cluster, index, &to);
    if (g.cut && (to == L + 1 || m->from == L + 1)) {
        mem_cluster_drop(g.cluster, index);
        return true;
    }
    return mem_cluster_deliver(g.cluster, index);
}

/* Steps every member and the network until nothing is left. Checks nothing:
 * the tests do. */
static void pump(void)
{
    for (size_t turn = 0; turn < 100000; turn++) {
        bool progress = false;
        for (uint32_t i = 0; i < NODES; i++) {
            const struct mem_step s = mem_node_event(g.nodes[i], NULL);
            CHECK(s.result == VSR_OK || s.result == VSR_AGAIN);
            progress |= s.emitted != 0 || (s.flags & VSR_UPDATE_MORE) != 0;
            for (size_t k = 0; k < mem_node_effects(g.nodes[i]); k++) {
                if (g.held[i] != 0 &&
                    mem_node_effect(g.nodes[i], k)->type == g.held[i])
                    continue;
                if (mem_node_complete(g.nodes[i], k, VSR_IO_OK)) {
                    progress = true;
                    break;
                }
            }
        }
        for (size_t i = 0; i < mem_cluster_messages(g.cluster); i++) {
            if (deliver(i)) {
                progress = true;
                break;
            }
        }
        if (!progress)
            return;
    }
    CHECK(false);
}

static void tick(void)
{
    g.now += 5;
    for (uint32_t i = 0; i < NODES; i++) {
        uint32_t tries = 0;
        while (mem_node_time(g.nodes[i], g.now).consumed == 0)
            CHECK(++tries < 1000);
    }
    pump();
}

static void submit(uint32_t type, const void *body)
{
    const struct vsr_request request = {
        {{++g.client, 1}, 1}, status(P).epoch, type, 0, body};
    const struct vsr_event event = {VSR_EVENT_REQUEST, 0, g.client, &request,
                                    1};
    CHECK(mem_node_event(g.nodes[P], &event).consumed == 1);
    pump();
}

static void command(void)
{
    const struct vsr_span span = {"command", 7};
    const struct vsr_blob body = {&span, span.size, 1, 0};
    submit(VSR_REQUEST_COMMAND, &body);
}

/* Ticks until member i has an operation of this type, which stays there. */
static void await(uint32_t i, uint32_t type)
{
    g.held[i] = type;
    for (uint32_t k = 0; k < 100 && find(i, type) == SIZE_MAX; k++)
        tick();
    CHECK(find(i, type) != SIZE_MAX);
}

/* Member i's core is told that the application ran the next command, which it
 * didn't. */
static void overstate(uint32_t i)
{
    struct vsr_value results[8];
    const struct vsr_applied applied = {results, 1, 0};
    const uint64_t before = mem_node_applied(g.nodes[i]);
    CHECK(status(i).applied == before);
    g.held[i] = VSR_OP_APPLY;
    command();
    await(i, VSR_OP_APPLY);
    const size_t index = find(i, VSR_OP_APPLY);
    const struct vsr_apply *apply = mem_node_effect(g.nodes[i], index)->data;
    CHECK(apply->batch.count == 1);
    memset(results, 0, sizeof(results));
    CHECK(mem_node_notify(g.nodes[i], index, VSR_IO_OK, &applied).consumed ==
          1);
    CHECK(status(i).applied == before + 1);
    CHECK(mem_node_applied(g.nodes[i]) == before);
}

/* A group whose applications are all at LAST. */
static void start(void)
{
    const struct vsr_membership seed = {0, members, NODES, 1};
    memset(&g, 0, sizeof(g));
    g.cluster = mem_cluster_create();
    for (uint32_t i = 0; i < NODES; i++) {
        const struct vsr_options options = mem_options(i + 1, &seed);
        g.nodes[i] = mem_cluster_add(g.cluster, &options);
    }
    tick();
    for (uint32_t i = 0; i < LAST; i++)
        command();
    for (uint32_t k = 0; k < 10; k++)
        tick();
    for (uint32_t i = 0; i < NODES; i++)
        CHECK(status(i).applied == LAST && status(i).checkpoint_op == 0);
    mem_cluster_check(g.cluster);
}

/* Until L has been told to install epoch 1 from nothing, and hasn't. */
static void install_pending(void)
{
    const struct vsr_membership next = {1, members, NODES, 1};
    g.cut = true;
    submit(VSR_REQUEST_RECONFIGURE, &next);
    CHECK(status(P).epoch == 1 && status(N).epoch == 1);
    CHECK(status(L).epoch == 0);
    g.cut = false;
    await(L, VSR_OP_SNAPSHOT_INSTALL);
    const struct vsr_snapshot_task *task =
        mem_node_effect(g.nodes[L], find(L, VSR_OP_SNAPSHOT_INSTALL))->data;
    CHECK(task->op == 0 && mem_node_applied(g.nodes[L]) == LAST);
}

static void install_runs(void)
{
    CHECK(mem_node_execute(g.nodes[L], find(L, VSR_OP_SNAPSHOT_INSTALL),
                           VSR_IO_OK));
    CHECK(mem_node_applied(g.nodes[L]) == 0);
}

static void install_completes(void)
{
    CHECK(mem_node_complete(g.nodes[L], find(L, VSR_OP_SNAPSHOT_INSTALL),
                            VSR_IO_OK));
    CHECK(status(L).applied == 0);
}

static void caught_up(void)
{
    g.held[L] = 0;
    for (uint32_t k = 0; k < 200; k++) {
        if (status(L).state == VSR_STATE_NORMAL &&
            status(L).applied == status(P).applied)
            return;
        tick();
    }
    CHECK(false);
}

/* Whether mem_cluster_check aborts on the applied positions. */
static void expect_refusal(void)
{
    char text[512];
    size_t length = 0;
    ssize_t got;
    int ends[2];
    int result;
    CHECK(pipe(ends) == 0);
    const pid_t child = fork();
    CHECK(child >= 0);
    if (child == 0) {
        CHECK(dup2(ends[1], STDERR_FILENO) == STDERR_FILENO);
        mem_cluster_check(g.cluster);
        _exit(0);
    }
    CHECK(close(ends[1]) == 0);
    while ((got = read(ends[0], text + length, sizeof(text) - 1 - length)) > 0)
        length += (size_t)got;
    CHECK(got == 0 && close(ends[0]) == 0);
    text[length] = '\0';
    CHECK(waitpid(child, &result, 0) == child);
    CHECK(WIFSIGNALED(result) && WTERMSIG(result) == SIGABRT);
    CHECK(strstr(text, "status.applied <= node->applied") != NULL);
}

static void install_takes_back(void)
{
    start();
    install_pending();
    mem_cluster_check(g.cluster);
    install_runs();
    CHECK(status(L).applied == LAST);
    mem_cluster_check(g.cluster);
    install_completes();
    mem_cluster_check(g.cluster);
    caught_up();
    mem_cluster_check(g.cluster);
    mem_cluster_destroy(g.cluster);
}

static void refused_until_the_install_runs(int how)
{
    start();
    overstate(L);
    expect_refusal();
    install_pending();
    expect_refusal();
    CHECK(mem_node_execute(g.nodes[L], find(L, VSR_OP_SNAPSHOT_INSTALL), how));
    if (how == VSR_IO_OK)
        mem_cluster_check(g.cluster);
    else
        expect_refusal();
    mem_cluster_destroy(g.cluster);
}

static void refused_on_another_member(void)
{
    start();
    install_pending();
    install_runs();
    mem_cluster_check(g.cluster);
    overstate(N);
    CHECK(find(L, VSR_OP_SNAPSHOT_INSTALL) != SIZE_MAX);
    expect_refusal();
    mem_cluster_destroy(g.cluster);
}

static void refused_after_the_install(bool crash)
{
    start();
    install_pending();
    install_runs();
    if (crash) {
        mem_node_crash(g.nodes[L]);
        mem_cluster_check(g.cluster);
        CHECK(mem_node_restart(g.nodes[L], (struct vsr_id){9, 1}) == VSR_OK);
    } else {
        install_completes();
    }
    caught_up();
    mem_cluster_check(g.cluster);
    overstate(L);
    expect_refusal();
    mem_cluster_destroy(g.cluster);
}

int main(void)
{
    install_takes_back();
    refused_until_the_install_runs(VSR_IO_OK);
    refused_until_the_install_runs(VSR_IO_FAILED);
    refused_on_another_member();
    refused_after_the_install(false);
    refused_after_the_install(true);
    return 0;
}
