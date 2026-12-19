#ifndef VSR_TEST_MEMORY_CLUSTER_H
#define VSR_TEST_MEMORY_CLUSTER_H

#include "lib/memory.h"

/* Fully in-memory deterministic host. Selection is explicit; no clocks,
 * threads, sockets, files, or hidden random choices. Indices are queue positions
 * and change after removal. Node pointers remain stable until destruction. */
struct mem_cluster;
struct mem_node;

struct mem_step {
    int result;
    uint32_t consumed;
    uint32_t emitted;
    uint32_t flags;
    uint64_t deadline;
};

/* Pluggable deterministic application. The default records a rolling checksum
 * of every command (see mem_node_checksum). Each node owns one opaque state
 * object; each snapshot owns one opaque serialized image of such a state.
 * apply writes at most capacity result bytes and returns the result code;
 * capture returns a malloc'd image the host frees. reset returns the state to
 * genesis (crash, or a genesis SNAPSHOT_INSTALL). Witnesses never apply. */
struct mem_application {
    void *(*create)(void);
    void (*destroy)(void *state);
    void (*reset)(void *state);
    int32_t (*apply)(void *state, const struct vsr_entry *entry, char *result,
                     size_t capacity, size_t *length);
    void *(*capture)(const void *state, size_t *size);
    void (*install)(void *state, const void *image, size_t size);
};

struct mem_cluster *mem_cluster_create(void);
void mem_cluster_destroy(struct mem_cluster *cluster);
/* Select the application before adding nodes; NULL keeps the checksum. */
void mem_cluster_set_application(struct mem_cluster *cluster,
                                 const struct mem_application *application);
/* Every captured checkpoint carries a manifest of count spans (span i has
 * i + 1 bytes); count <= VSR_MAX_SPANS, and the manifest_bytes limit must
 * hold their total. Set before adding nodes; zero keeps empty manifests. */
void mem_cluster_set_manifest_spans(struct mem_cluster *cluster,
                                    uint32_t count);
void *mem_node_application(const struct mem_node *node);
struct mem_node *mem_cluster_add(struct mem_cluster *cluster,
                                 const struct vsr_options *options);
struct vsr_options mem_options(uint64_t replica,
                               const struct vsr_membership *membership);
struct mem_node *mem_cluster_find(const struct mem_cluster *cluster,
                                  uint64_t replica);
struct vsr *mem_node_core(struct mem_node *node);
struct mem_store *mem_node_store(struct mem_node *node);
uint64_t mem_node_id(const struct mem_node *node);
bool mem_node_alive(const struct mem_node *node);
void mem_node_output_capacity(struct mem_node *node, uint32_t capacity);
/* Clones the complete input graph and chooses its lease. COMPLETE events are
 * submitted through mem_node_complete. A NULL input drains runnable work. */
struct mem_step mem_node_event(struct mem_node *node,
                               const struct vsr_event *event);
struct mem_step mem_node_time(struct mem_node *node, uint64_t now);
/* Reports room to one replica's core, entries or new clients beyond the STOREs
 * it has emitted. A restarted node has no limit until it is told again. */
struct mem_step mem_node_room(struct mem_node *node, uint64_t entries);
struct mem_step mem_node_client_room(struct mem_node *node, uint64_t clients);
/* Gives a node a log that only so many records fit in, 0 for any number. An
 * APPEND takes one for each entry, and whatever else its STORE changes one more.
 * They are free again below the floor of docs/design/decisions/freeing-floor.md.
 * Before each step the node then gives its core a ROOM: what is free, less 16,
 * less 3 for each op whose result isn't stored, divided by 4, and no more than
 * leaves (bound - 16) / 4 such ops: an entry's record, one to store it again,
 * its commitment and its result. A STORE past the bound aborts. Restarts keep the log, and a lost disk empties it. */
void mem_node_bound_log(struct mem_node *node, uint64_t records);
uint64_t mem_node_log_used(const struct mem_node *node);
uint64_t mem_node_log_room(const struct mem_node *node);
size_t mem_node_leases(const struct mem_node *node);
size_t mem_node_effects(const struct mem_node *node);
const struct vsr_op *mem_node_effect(const struct mem_node *node, size_t index);
/* Execution and notification are independent so writes/sends can finish before
 * their completion events arrive. False means an external dependency is still
 * pending (e.g. a preceding STORE or a future snapshot revision). */
bool mem_node_execute(struct mem_node *node, size_t index, int status);
bool mem_node_complete(struct mem_node *node, size_t index, int status);
/* Explicit completion injection for contract tests. Does not execute the
 * effect. A rejected event leaves the effect active; consumed completion ends
 * its graph lifetime. Data is cloned using the pending operation's schema. */
struct mem_step mem_node_notify(struct mem_node *node, size_t index, int status,
                                const void *data);
size_t mem_cluster_messages(const struct mem_cluster *cluster);
const struct vsr_message *mem_cluster_message(const struct mem_cluster *cluster,
                                              size_t index, uint64_t *to);
bool mem_cluster_deliver(struct mem_cluster *cluster, size_t index);
/* Exercise a receiver against a committed boundary in an old-epoch offer.
 * Retain the queued offer's actual history and nonce, but supply the stated
 * commitment to the receiver in the offer and each chunk. This is a fixture,
 * not a claim that the source has emitted that commitment. */
bool mem_cluster_deliver_offer_as_committed(struct mem_cluster *cluster,
                                            size_t index, uint64_t committed);
void mem_cluster_drop(struct mem_cluster *cluster, size_t index);
void mem_cluster_duplicate(struct mem_cluster *cluster, size_t index);
/* Rounds: each live node drains if runnable and executes/completes one effect
 * (from a rotating start), then the oldest deliverable message is delivered;
 * until a round makes no progress or the supplied action budget is exhausted.
 * Returns the actions taken. Does not advance logical time. */
size_t mem_cluster_run(struct mem_cluster *cluster, size_t budget);
void mem_node_crash(struct mem_node *node);
/* A crash after which the store keeps every revision through this one, which
 * lies between its durable and its readable one, as if the medium had got that
 * far by itself. The snapshots follow mem_node_crash's rule: the durable ones
 * stay. It aborts on a revision outside that range, and on one that a RECLAIM
 * freed (mem_node_keep_unflushed). */
void mem_node_crash_keep(struct mem_node *node, uint64_t sequence);
/* Makes a node keep, from now on and across restarts, every revision that a
 * crash could leave, whatever a RECLAIM names, for mem_node_crash_keep. The
 * oracles still take a reclaimed one for gone. Each revision is a whole copy of
 * the log and the client table, and nothing but a sync bounds their number: a
 * long run under VSR_REPLICATED grows large. A RECLAIM on a node with a bounded
 * log syncs, so there a crash leaves nothing below the last RECLAIM. */
void mem_node_keep_unflushed(struct mem_node *node);
/* Flushes what a live node has written so far, independently of any core
 * SYNC. A later crash leaves at least this in its store and its snapshots. */
void mem_node_flush(struct mem_node *node);
/* The disk of a crashed node is lost: its store and its snapshots are empty
 * at the next restart, synced or not. The cluster's record of what the node
 * applied and committed stays, so the oracles still compare it. Call it
 * between mem_node_crash and mem_node_restart; it aborts on a live node. */
void mem_node_lose_disk(struct mem_node *node);
/* Gives a crashed node the seed of its later starts. Without one a restart
 * repeats the seed of the last start. It aborts on a live node. */
void mem_node_seed(struct mem_node *node, const struct vsr_membership *seed);
/* Adds one synthetic hard-state record to a crashed node's store
 * and its log accounting, then persists it. For synthetic recovery fixtures. */
/* Adds and flushes a hand-built revision while the node is down. */
void mem_node_seed_store(struct mem_node *node, const struct vsr_store *store);
void mem_node_seed_hard(struct mem_node *node,
                        const struct vsr_hard_state *hard);
int mem_node_restart(struct mem_node *node, struct vsr_id incarnation);
uint64_t mem_node_applied(const struct mem_node *node);
uint64_t mem_node_checksum(const struct mem_node *node);
const struct vsr_entry *mem_node_history(const struct mem_node *node,
                                         uint64_t op);
size_t mem_node_replies(const struct mem_node *node);
const struct vsr_reply *mem_node_reply(const struct mem_node *node,
                                       size_t index, uint64_t *route);
size_t mem_node_reads(const struct mem_node *node);
const struct vsr_read_fence *mem_node_read(const struct mem_node *node,
                                           size_t index);
/* Checks agreement of all externally executed histories, and exposed core
 * progress against adapter frontiers. Historical execution survives crashes.
 * A core may report more than its application has applied only while a
 * SNAPSHOT_INSTALL has run and its completion hasn't been consumed. */
void mem_cluster_check(const struct mem_cluster *cluster);

#endif /* VSR_TEST_MEMORY_CLUSTER_H */
