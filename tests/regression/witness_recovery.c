#include "config.h"

#include "lib/check.h"
#include "lib/memory_cluster.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* Regression for `tests/fuzzy/cluster 32 1 600 quiet 221` (also 315, and 9476
 * at profile 128).
 *
 * A witness that lost its state recovered from the primary at once. It adopted
 * the primary's checkpoint, which names the committed prefix and holds none of
 * it. The other full member lagged, so the primary alone held the prefix, and
 * when it lost its state next, writes that a client had been told were OK were
 * gone, though never more than f = 1 member was down. In the seeds nobody could
 * fetch the image that the witness named, and the group never committed again.
 *
 * - one_image is that schedule. The witness waits until the other full member
 *   has caught up, and the writes outlive the primary.
 * - kept_prefix: a full member holds the prefix but not the image, whose only
 *   copy is lost, and elects itself with the witness's history. It must apply
 *   its own log.
 * - other_entry: a full member holds another entry at the checkpoint's op, so
 *   its prefix proves nothing and it installs the image.
 * - spare_member: of four full members, f + 1 = 3 are enough while one is down.
 * - short_answer: q members answer, one of them a full member without the
 *   prefix.
 * - demoted: the member was full in the group it restarts with and is a witness
 *   in the current one, which is what counts.
 *
 * Each runs under both durability policies. The demoted case loses the disk
 * in both: the handoff flushed epoch 1 even under VSR_REPLICATED.
 * docs/design/decisions/witness-recovers-after-full-members.md gives the rule. */

enum { MAX = 5, COMMANDS = 16 };
enum mode { REPLICATED, DISK_LOST };

static struct {
    struct mem_cluster *cluster;
    struct mem_node *nodes[MAX];
    uint32_t count;
    uint32_t witness; /* The member that loses its state first. */
    uint64_t now;
    uint64_t incarnation;
    uint32_t cut[MAX]; /* Members whose messages don't reach this one. */
    uint32_t quiet;    /* Members that get no COMMIT. */
    uint32_t fetches[MAX];
    /* Recovery answers that reached the witness, and the last one's number. */
    uint32_t answers[MAX];
    uint64_t number[MAX];
} g;

static uint32_t bit(uint32_t i)
{
    return UINT32_C(1) << i;
}

static struct vsr_status status(uint32_t i)
{
    struct vsr_status s;
    vsr_get_status(mem_node_core(g.nodes[i]), &s);
    CHECK(s.failure.code == VSR_FAILURE_NONE);
    return s;
}

static bool normal(uint32_t i)
{
    return status(i).state == VSR_STATE_NORMAL;
}

static void cut(uint32_t a, uint32_t b)
{
    g.cut[a] |= bit(b);
    g.cut[b] |= bit(a);
}

static void heal(void)
{
    memset(g.cut, 0, sizeof(g.cut));
}

static bool deliver(size_t index)
{
    uint64_t target;
    const struct vsr_message *m =
        mem_cluster_message(g.cluster, index, &target);
    const uint32_t from = (uint32_t)m->from - 1, to = (uint32_t)target - 1;
    if ((g.cut[to] & bit(from)) != 0 ||
        ((g.quiet & bit(to)) != 0 && m->type == VSR_MSG_COMMIT)) {
        mem_cluster_drop(g.cluster, index);
        return true;
    }
    const bool answer = to == g.witness && m->type == VSR_MSG_RECOVERY_RESPONSE;
    const uint64_t number = m->number;
    if (!mem_cluster_deliver(g.cluster, index))
        return false;
    if (answer) {
        g.answers[from]++;
        g.number[from] = number;
    }
    return true;
}

/* Steps every member and the network until nothing is left. Time stands still.
 */
static void pump(void)
{
    for (size_t turn = 0; turn < 200000; turn++) {
        bool progress = false;
        for (uint32_t i = 0; i < g.count; i++) {
            if (!mem_node_alive(g.nodes[i]))
                continue;
            const struct mem_step s = mem_node_event(g.nodes[i], NULL);
            if (s.emitted != 0 || (s.flags & VSR_UPDATE_MORE) != 0)
                progress = true;
            for (size_t j = 0; j < mem_node_effects(g.nodes[i]); j++) {
                const bool fetch = mem_node_effect(g.nodes[i], j)->type ==
                                   VSR_OP_SNAPSHOT_FETCH;
                if (mem_node_complete(g.nodes[i], j, VSR_IO_OK)) {
                    g.fetches[i] += fetch ? 1 : 0;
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
        mem_cluster_check(g.cluster);
        if (!progress)
            return;
    }
    CHECK(false);
}

/* Time passes for some members only. */
static void run(uint32_t ticks, uint32_t some)
{
    for (uint32_t k = 0; k < ticks; k++) {
        g.now++;
        for (uint32_t i = 0; i < g.count; i++) {
            if ((some & bit(i)) == 0 || !mem_node_alive(g.nodes[i]))
                continue;
            uint32_t tries = 0;
            while (mem_node_time(g.nodes[i], g.now).consumed == 0)
                CHECK(++tries < 1000);
        }
        pump();
    }
}

static void submit(uint32_t at, uint64_t client, uint32_t type,
                   const void *body)
{
    const struct vsr_request request = {
        {{client, 1}, 1}, status(at).epoch, type, 0, body};
    const struct vsr_event event = {VSR_EVENT_REQUEST, 0, client, &request, 1};
    CHECK(mem_node_event(g.nodes[at], &event).consumed == 1);
    pump();
}

/* The text of the write that op commits, its client's only one. */
static const char *text(uint64_t op)
{
    static char texts[COMMANDS][16];
    CHECK(op < COMMANDS);
    (void)snprintf(texts[op], sizeof(texts[op]), "write %u", (unsigned)op);
    return texts[op];
}

static void write_op(uint32_t at, uint64_t client, const char *words)
{
    const struct vsr_span span = {words, strlen(words)};
    const struct vsr_blob body = {&span, span.size, 1, 0};
    submit(at, client, VSR_REQUEST_COMMAND, &body);
}

/* Each write commits as the op it is named after, and its client is told OK. */
static void commit(uint32_t at, uint64_t first, uint64_t last)
{
    for (uint64_t op = first; op <= last; op++) {
        write_op(at, 100 + op, text(op));
        const size_t replies = mem_node_replies(g.nodes[at]);
        CHECK(replies != 0);
        uint64_t route;
        const struct vsr_reply *reply =
            mem_node_reply(g.nodes[at], replies - 1, &route);
        CHECK(route == 100 + op);
        CHECK(reply->status == VSR_REPLY_OK && reply->op == op);
    }
}

/* A full member has executed these writes, and what it would answer from now
 * includes them. */
static void check_applied(uint32_t i, uint64_t last)
{
    CHECK(normal(i) && status(i).role == VSR_MEMBER_FULL);
    CHECK(status(i).applied == last && mem_node_applied(g.nodes[i]) == last);
    for (uint64_t op = 1; op <= last; op++) {
        const struct vsr_entry *entry = mem_node_history(g.nodes[i], op);
        const struct vsr_span span = {text(op), strlen(text(op))};
        const struct vsr_blob body = {&span, span.size, 1, 0};
        CHECK(entry != NULL && entry->type == VSR_REQUEST_COMMAND);
        CHECK(mem_blob_equal(entry->body, &body));
    }
}

static const struct vsr_recovered *readable(uint32_t i)
{
    const struct mem_store *store = mem_node_store(g.nodes[i]);
    const struct vsr_recovered *record =
        mem_store_recovered(store, mem_store_readable(store));
    CHECK(record != NULL);
    return record;
}

static void publish(uint32_t i, uint64_t op)
{
    const struct vsr_event event = {VSR_EVENT_CHECKPOINT, 0, 0, NULL, 0};
    CHECK(mem_node_event(g.nodes[i], &event).consumed == 1);
    pump();
    CHECK(status(i).checkpoint_op == op);
    CHECK(readable(i)->log_begin == op + 1);
}

static void lose(uint32_t i, enum mode loss)
{
    mem_node_crash(g.nodes[i]);
    if (loss == DISK_LOST)
        mem_node_lose_disk(g.nodes[i]);
    CHECK(mem_store_durable(mem_node_store(g.nodes[i])) == 0);
}

static void restart(uint32_t i)
{
    CHECK(mem_node_restart(g.nodes[i], (struct vsr_id){++g.incarnation, 1}) ==
          VSR_OK);
    memset(g.answers, 0, sizeof(g.answers));
    memset(g.number, 0, sizeof(g.number));
    run(1, bit(i));
}

/* Time passes for these members until one of them is NORMAL. */
static void await_normal(uint32_t i, uint32_t some)
{
    for (uint32_t k = 0; k < 400 && !normal(i); k++)
        run(1, some);
    CHECK(normal(i));
}

/* The witness gets the answers of these members again and again, and doesn't
 * take them for enough. */
static void check_waits(uint32_t some, uint32_t senders)
{
    run(30, some);
    CHECK(status(g.witness).state == VSR_STATE_RECOVERING);
    CHECK(status(g.witness).checkpoint_op == 0);
    for (uint32_t i = 0; i < g.count; i++)
        CHECK((senders & bit(i)) != 0 ? g.answers[i] >= 3 : g.answers[i] == 0);
}

static void check_recovered(uint64_t op)
{
    const struct vsr_status s = status(g.witness);
    CHECK(s.state == VSR_STATE_NORMAL && s.role == VSR_MEMBER_WITNESS);
    CHECK(s.checkpoint_op == op);
    CHECK(readable(g.witness)->log_begin == op + 1);
}

/* Time passes for these members until one of them leads the rest. */
static uint32_t elect(uint32_t some)
{
    for (uint32_t k = 0; k < 600; k++) {
        bool together = true;
        uint32_t primary = MAX;
        for (uint32_t i = 0; i < g.count; i++) {
            if ((some & bit(i)) == 0)
                continue;
            together = together && normal(i);
            if (normal(i) && status(i).primary == (uint64_t)i + 1)
                primary = i;
        }
        for (uint32_t i = 0; together && primary != MAX && i < g.count; i++)
            if ((some & bit(i)) != 0)
                together = status(i).view == status(primary).view;
        if (together && primary != MAX)
            return primary;
        run(1, some);
    }
    CHECK(false);
}

static void start(const struct vsr_member *members, uint32_t count,
                  uint32_t faults, uint32_t witness, enum mode mode)
{
    const struct vsr_membership membership = {0, members, count, faults};
    memset(&g, 0, sizeof(g));
    g.count = count;
    g.witness = witness;
    g.incarnation = 900;
    g.cluster = mem_cluster_create();
    for (uint32_t i = 0; i < count; i++) {
        struct vsr_options o = mem_options((uint64_t)i + 1, &membership);
        o.durability = mode == REPLICATED ? VSR_REPLICATED : VSR_DURABLE;
        g.nodes[i] = mem_cluster_add(g.cluster, &o);
    }
    run(1, UINT32_MAX);
}

static void one_image(enum mode mode)
{
    enum { P, O, W };
    static const struct vsr_member members[] = {{1, VSR_MEMBER_FULL, 0},
                                                {2, VSR_MEMBER_FULL, 0},
                                                {3, VSR_MEMBER_WITNESS, 0}};
    start(members, 3, 1, W, mode);

    /* 1. P and W commit, O gets nothing, and P trims. */
    cut(P, O);
    commit(P, 1, 3);
    CHECK(status(W).committed == 3 && readable(O)->log_end == 1);
    publish(P, 3);

    /* 2. W loses its state. Both others answer it, O that it has nothing. O's
     * clock stands still, so it doesn't change view. */
    lose(W, mode);
    restart(W);
    check_waits(bit(P) | bit(W), bit(P) | bit(O));
    CHECK(g.number[P] == 3 && g.number[O] == 0);

    /* 3. O catches up. It lacks the prefix, so it fetches the image, and W
     * hears of it in the round that is still open. */
    heal();
    await_normal(W, UINT32_MAX);
    CHECK(g.number[O] == 3 && g.fetches[O] == 1);
    check_applied(O, 3);
    check_recovered(3);

    /* 4. P loses its state. */
    lose(P, mode);
    CHECK(elect(bit(O) | bit(W)) == O);
    commit(O, 4, 4);
    restart(P);
    await_normal(P, UINT32_MAX);
    run(12, UINT32_MAX);
    check_applied(O, 4);
    check_applied(P, 4);
    CHECK(mem_node_checksum(g.nodes[P]) == mem_node_checksum(g.nodes[O]));
    CHECK(normal(W) && status(W).committed == 4);
    mem_cluster_destroy(g.cluster);
}

/* The witness has the lower ID, so of two equal histories the new primary
 * selects the witness's. */
static void kept_prefix(enum mode mode)
{
    enum { P, W, O };
    static const struct vsr_member members[] = {{1, VSR_MEMBER_FULL, 0},
                                                {2, VSR_MEMBER_WITNESS, 0},
                                                {3, VSR_MEMBER_FULL, 0}};
    start(members, 3, 1, W, mode);

    /* 1. O has prepared op 3 and doesn't know that it committed. */
    commit(P, 1, 2);
    run(12, UINT32_MAX);
    g.quiet = bit(O);
    commit(P, 3, 3);
    CHECK(status(O).applied == 2 && readable(O)->log_end == 4);
    publish(P, 3);

    /* 2. W recovers at once: P and O hold the prefix. */
    lose(W, mode);
    restart(W);
    await_normal(W, bit(P) | bit(W));
    CHECK(g.number[O] == 3);
    check_recovered(3);
    CHECK(status(O).applied == 2);

    /* 3. The only image is lost with P. */
    lose(P, mode);
    CHECK(elect(bit(O) | bit(W)) == O);
    CHECK(g.fetches[O] == 0);
    CHECK(status(O).view == 1 && status(O).checkpoint_op == 0);
    check_applied(O, 3);

    g.quiet = 0;
    commit(O, 4, 4);
    restart(P);
    await_normal(P, UINT32_MAX);
    run(12, UINT32_MAX);
    check_applied(O, 4);
    check_applied(P, 4);
    CHECK(mem_node_checksum(g.nodes[P]) == mem_node_checksum(g.nodes[O]));
    mem_cluster_destroy(g.cluster);
}

static void other_entry(enum mode mode)
{
    enum { P, O, W };
    static const struct vsr_member members[] = {{1, VSR_MEMBER_FULL, 0},
                                                {2, VSR_MEMBER_FULL, 0},
                                                {3, VSR_MEMBER_WITNESS, 0}};
    start(members, 3, 1, W, mode);
    commit(P, 1, 2);
    run(12, UINT32_MAX);

    /* P proposes an op 3 that nobody gets, and the others commit another. */
    cut(P, O);
    cut(P, W);
    write_op(P, 200, "never committed");
    CHECK(status(P).applied == 2 && readable(P)->log_end == 4);
    CHECK(elect(bit(O) | bit(W)) == O);
    commit(O, 3, 3);
    publish(O, 3);

    heal();
    run(12, UINT32_MAX);
    CHECK(g.fetches[P] == 1);
    check_applied(P, 3);
    CHECK(mem_node_checksum(g.nodes[P]) == mem_node_checksum(g.nodes[O]));
    mem_cluster_destroy(g.cluster);
}

static const struct vsr_member four_full[] = {{1, VSR_MEMBER_FULL, 0},
                                              {2, VSR_MEMBER_FULL, 0},
                                              {3, VSR_MEMBER_FULL, 0},
                                              {4, VSR_MEMBER_FULL, 0},
                                              {5, VSR_MEMBER_WITNESS, 0}};

static void spare_member(enum mode mode)
{
    enum { P, A, B, DOWN, W };
    start(four_full, 5, 2, W, mode);
    mem_node_crash(g.nodes[DOWN]);
    commit(P, 1, 3);
    publish(P, 3);
    lose(W, mode);
    restart(W);
    await_normal(W, bit(P) | bit(W));
    CHECK(g.number[P] == 3 && g.number[A] == 3 && g.number[B] == 3);
    CHECK(g.answers[DOWN] == 0);
    check_recovered(3);
    mem_cluster_destroy(g.cluster);
}

static void short_answer(enum mode mode)
{
    enum { P, A, LATE, DOWN, W };
    start(four_full, 5, 2, W, mode);
    mem_node_crash(g.nodes[DOWN]);
    cut(P, LATE);
    commit(P, 1, 3);
    publish(P, 3);
    lose(W, mode);
    restart(W);
    /* The clocks of A and LATE stand still, so neither changes view. */
    check_waits(bit(P) | bit(W), bit(P) | bit(A) | bit(LATE));
    CHECK(g.number[P] == 3 && g.number[A] == 3 && g.number[LATE] == 0);

    heal();
    await_normal(W, UINT32_MAX);
    CHECK(g.number[LATE] == 3);
    check_applied(LATE, 3);
    check_recovered(3);
    mem_cluster_destroy(g.cluster);
}

static void demoted(enum mode mode)
{
    enum { P, O, W };
    static const struct vsr_member before[] = {{1, VSR_MEMBER_FULL, 0},
                                               {2, VSR_MEMBER_FULL, 0},
                                               {3, VSR_MEMBER_FULL, 0}};
    static const struct vsr_member after[] = {{1, VSR_MEMBER_FULL, 0},
                                              {2, VSR_MEMBER_FULL, 0},
                                              {3, VSR_MEMBER_WITNESS, 0}};
    const struct vsr_membership next = {1, after, 3, 1};
    start(before, 3, 1, W, mode);

    /* The boundary is op 1, and the others commit op 2 without O. */
    submit(P, 100, VSR_REQUEST_RECONFIGURE, &next);
    run(30, UINT32_MAX);
    for (uint32_t i = 0; i < 3; i++)
        CHECK(normal(i) && status(i).epoch == 1 && status(i).view == 0 &&
              status(i).configuration->phase == VSR_EPOCH_STEADY);
    cut(P, O);
    commit(P, 2, 2);
    publish(P, 2);

    /* W starts again as a full member of the first group, and keeps that role
     * while it recovers in the second. Lose the disk so the epoch 1 flush
     * cannot preserve the demotion. */
    lose(W, DISK_LOST);
    restart(W);
    check_waits(bit(P) | bit(W), bit(P) | bit(O));
    CHECK(status(W).epoch == 1 && status(W).role == VSR_MEMBER_FULL);
    CHECK(g.number[P] == 2 && g.number[O] == 1);

    heal();
    await_normal(W, UINT32_MAX);
    CHECK(g.number[O] == 2 && status(O).applied == 2);
    CHECK(status(W).checkpoint_op == 2);
    mem_cluster_destroy(g.cluster);
}

int main(int argc, char **argv)
{
    /* With an argument, only the schedules whose name starts with it. */
    const char *only = argc > 1 ? argv[1] : "";
#define RUN(name, call)                                                        \
    do {                                                                       \
        if (strncmp(name, only, strlen(only)) == 0) {                          \
            printf("%s\n", name);                                              \
            (void)fflush(stdout);                                              \
            call;                                                              \
        }                                                                      \
    } while (0)
    RUN("image replicated", one_image(REPLICATED));
    RUN("image lost", one_image(DISK_LOST));
    RUN("kept replicated", kept_prefix(REPLICATED));
    RUN("kept lost", kept_prefix(DISK_LOST));
    RUN("other replicated", other_entry(REPLICATED));
    RUN("other lost", other_entry(DISK_LOST));
    RUN("spare replicated", spare_member(REPLICATED));
    RUN("spare lost", spare_member(DISK_LOST));
    RUN("short replicated", short_answer(REPLICATED));
    RUN("short lost", short_answer(DISK_LOST));
    RUN("demoted replicated", demoted(REPLICATED));
    RUN("demoted lost", demoted(DISK_LOST));
    return 0;
}
