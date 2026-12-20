#ifndef VSR_PROTOCOL_H
#define VSR_PROTOCOL_H

#include "internal.h"
#include "objects.h"
#include "reads.h"
#include "shapes.h"

/* Completion tags are partitioned so extension modules can own their effects. */
enum vsr_protocol_tag {
    VSR_TAG_BOOT = 1,
    VSR_TAG_STORE,
    VSR_TAG_SYNC,
    VSR_TAG_INSTALL,
    VSR_TAG_CLIENT,
    VSR_TAG_REQUEST,
    VSR_TAG_LOG,
    VSR_TAG_APPLY,
    VSR_TAG_SEND,
    VSR_TAG_REPLY,
    VSR_TAG_RECLAIM,
    VSR_TAG_EXTENSION = 256
};

enum vsr_route_state {
    VSR_ROUTE_FREE,
    VSR_ROUTE_CLIENT,
    VSR_ROUTE_CLIENT_LOADING,
    VSR_ROUTE_REQUEST,
    VSR_ROUTE_REQUEST_LOADING,
    VSR_ROUTE_DECIDE,
    VSR_ROUTE_WAIT,
    VSR_ROUTE_REPLY
};

struct vsr_peer {
    uint64_t id;
    uint64_t prepared;
    uint64_t sent;
    uint64_t commit_sent;
    uint64_t retry_at;
    bool sending;
    bool heartbeat;
};

struct vsr_log_slot {
    struct vsr_entry entry;
    uint64_t sequence; /* zero before APPEND submission */
    uint32_t lease;
    bool used;
    bool new_client; /* Proposed here for a client the store doesn't know. */
};

struct vsr_client_slot {
    struct vsr_id id;
    uint64_t completed;
    uint64_t completed_op;
    uint64_t request;
    uint64_t request_op;
    uint64_t stamp;
};

struct vsr_route {
    struct vsr_request request;
    struct vsr_client_record completed;
    uint64_t route;
    uint64_t op;
    uint64_t read_sequence;
    uint64_t history_generation;
    uint64_t latest;
    uint64_t latest_op;
    uint64_t check_epoch;
    struct vsr_read_round round; /* Confirms the view before a LIMIT. */
    uint64_t asked_at;           /* When it first asked for one. */
    uint32_t lease;
    uint32_t result_lease;
    uint32_t state;
    uint32_t reply;
    bool query;
    bool executed;
};

struct vsr_transaction {
    uint64_t sequence;
    uint64_t append_end;
    uint64_t committed;
    uint64_t clients_through;
    uint64_t begin; /* retained log begin after TRIM/RESTORE; zero otherwise */
    uint64_t emitted; /* now when published: VSR_WAITING_STORE dates it */
    bool restores;    /* replaces the indexed client base (RESTORE) */
    bool completed;
    bool flush; /* Must be durable even under VSR_REPLICATED. */
};

struct vsr_protocol {
    struct vsr_epoch epoch;
    struct vsr_membership current;
    struct vsr_membership previous;
    struct vsr_member current_members[VSR_MAX_MEMBERS];
    struct vsr_member previous_members[VSR_MAX_MEMBERS];
    struct vsr_peer peers[VSR_MAX_MEMBERS];
    struct vsr_log_slot *log;
    struct vsr_client_slot *clients;
    struct vsr_route *routes;
    struct vsr_transaction *transactions;
    struct vsr_entry *batch;
    struct vsr_client_record *results;
    uint64_t next_sequence;
    uint64_t safe_sequence;
    uint64_t sync_requested;
    uint64_t sync_completed;
    uint64_t flush_sequence; /* Latest STORE that needs a replicated SYNC. */
    /* log_begin describes the safe revision that offers name; readable_begin
     * describes stored_sequence, which every LOG, CLIENT and REQUEST load
     * names. readable_begin >= log_begin except while a foreign RESTORE has
     * rewound the readable log and its publication is still pending. */
    uint64_t log_begin;
    uint64_t readable_begin;
    uint64_t log_end;
    uint64_t written_end;
    uint64_t stable_end;
    uint64_t desired_commit;
    uint64_t stable_commit;
    uint64_t notified_commit;
    uint64_t proposed_boundary;
    /* Every result through this op is stored: after a restart, those that the
     * recovered store holds count before the replay reaches them. */
    uint64_t clients_stored;
    uint64_t clients_sequence;
    uint64_t applied_view;
    /* The commitment that the last transfer or restart ended with. What is
     * applied through there belongs to its replay, though replay is off. */
    uint64_t replay_through;
    uint64_t nonce_counter;
    uint64_t reclaim_sequence;
    uint64_t reclaimed_sequence;
    uint64_t last_normal_view;
    uint64_t promised;
    uint64_t survived;
    uint32_t origin;
    uint32_t partial;
    uint64_t rebase_sequence; /* Foreign RESTORE until its base is published. */
    /* The last hard state issued, by whichever module, or the recovered one;
     * its epoch is a copy, NULL before the first. The status can't tell: a
     * recovery stores NORMAL while it is still RECOVERING. */
    struct vsr_hard_state hard_issued;
    struct vsr_shape_epoch hard_epoch;
    uint64_t hard_sequence; /* The STORE that carried hard_issued. */
    uint64_t heartbeat_at;
    uint64_t election_at;
    uint64_t retry_at;
    uint64_t append_at;
    /* What the host last said the store takes beyond every STORE emitted, less
     * what was emitted since; UINT64_MAX is no limit. Entries of [written_end,
     * log_end) are accepted and not yet subtracted. */
    uint64_t entry_room;
    uint64_t client_room;
    /* Until then a message past the log's end shows no gap: this backup dropped
     * the end of a PREPARE for lack of room, and the primary sends it again. A
     * primary that no longer retains those entries doesn't, so it expires. */
    uint64_t cut_until;
    /* The move of a tail that nobody commits (move_poll in protocol.c): the
     * next op it stores again and the end of the ops it covers; move_end is 0
     * while none is under way. */
    uint64_t move_next;
    uint64_t move_end;
    /* The last STORE that stored entries, or the start's last sequence. */
    uint64_t entry_sequence;
    /* The last STORE with a TRUNCATE and no entries, 0 before the first. */
    uint64_t truncate_sequence;
    uint64_t load_first;
    uint64_t load_end;
    uint64_t cache_stamp;
    uint64_t history_generation;
    uint64_t results_through;
    uint64_t results_sequence;
    /* VSR_WAITING_ROOM: since when entries_left has been 0, or a checkpoint
     * was last published while it was (VSR_NO_DEADLINE while there is room),
     * and whether a CAPTURE failed or a SNAPSHOT_SYNC ended RETRY since. */
    uint64_t room_since;
    /* VSR_WAITING_QUORUM: since when this NORMAL primary has held a stable
     * entry above desired_commit, which was quorum_commit then and hasn't
     * changed; VSR_NO_DEADLINE while it holds none or isn't such a primary. */
    uint64_t quorum_since;
    uint64_t quorum_commit;
    uint32_t self;
    uint32_t transaction_capacity;
    uint32_t results_count;
    uint32_t results_lease;
    uint32_t peer_cursor;
    /* Peer whose next entries the outstanding log load fetches, served first
     * once they arrive; VSR_INDEX_NONE when the load is not for a peer of
     * the current configuration. */
    uint32_t load_peer;
    uint32_t route_cursor;
    uint32_t boot;
    bool hard_dirty;
    bool identity_pending;
    bool sync_busy;
    bool log_loading;
    bool reclaim_busy;
    bool application_busy;
    bool results_pending;
    bool replay;
    /* A start from a recovered store whose move hasn't come yet: the store
     * doesn't say whether truncate_sequence or a move was lost. */
    bool start_move;
    bool checkpoint_requested;
    bool room_failed;
    bool stopped;
    void *checkpoint;
    void *reads;
    void *extension; /* struct vsr_extension: transition, checkpoint, epochs
                        and reads modules, in this arena. */
};

static inline struct vsr_protocol *vsr_protocol(struct vsr *v)
{
    return v->protocol;
}
static inline const struct vsr_protocol *vsr_protocol_const(const struct vsr *v)
{
    return v->protocol;
}

/* Helpers are bounded by configured capacities. Metadata is copied by emit;
 * leases name the external graphs backing payload spans in that metadata. */
bool vsr_protocol_emit(struct vsr *v, uint32_t type, uint64_t arg, uint64_t tag,
                       const void *data, const uint32_t *leases, uint32_t count,
                       uint64_t completion_bytes);
bool vsr_protocol_send(struct vsr *v, uint64_t peer, uint32_t type,
                       uint64_t number, const void *body, uint32_t lease);
/* Every hard state is built here: memory, and what is issued and not yet taken
 * into memory. Its epoch may aim into a module's state, so hand it to a STORE,
 * which copies it, before anything changes. */
void vsr_protocol_hard(struct vsr *v, struct vsr_hard_state *hard);
void vsr_protocol_configuration(struct vsr *v, const struct vsr_epoch *epoch);
/* Invalidate client indexes and in-flight route reads after history rebasing. */
void vsr_protocol_history_changed(struct vsr *v);
/* Called after the foreign RESTORE is issued. Its hard state continues from
 * this point, and the working commitment moves once the transaction is safe. */
void vsr_protocol_rebase_begin(struct vsr *v, uint64_t sequence, uint64_t end,
                               const struct vsr_hard_state *hard);
/* Expose the working history after adoption of the safe installed record.
 * NORMAL does this itself; a completed learner or handoff may call it too. */
void vsr_protocol_history_installed(struct vsr *v);
struct vsr_log_slot *vsr_protocol_log_find(const struct vsr *v, uint64_t op);
bool vsr_protocol_log_put(struct vsr *v, const struct vsr_entry *entry,
                          uint32_t lease, uint64_t sequence);
void vsr_protocol_log_clear(struct vsr *v, uint64_t first);
void vsr_protocol_normal(struct vsr *v);
uint64_t vsr_protocol_available_bytes(const struct vsr *v);
bool vsr_protocol_load_log(struct vsr *v, uint64_t first, uint64_t end);

bool vsr_protocol_store(struct vsr *v, const struct vsr_change *changes,
                        uint32_t count, const uint32_t *leases,
                        uint32_t lease_count, uint64_t append_end,
                        uint64_t committed, uint64_t clients_through,
                        uint64_t *sequence);
bool vsr_protocol_ready(const struct vsr *v);
bool vsr_protocol_boundary_pending(const struct vsr *v);
/* The epoch module queues the old-view announcement once the new boundary
 * is durable. It supplies the retained old view and the peer's log position. */
bool vsr_protocol_final_commit(struct vsr *v, uint64_t peer, uint64_t view,
                               uint64_t first, uint64_t tag);
bool vsr_protocol_noop(struct vsr *v);
bool vsr_protocol_nonce(struct vsr *v, struct vsr_nonce *nonce);
/* Whether a client route waits for this read round, or for an earlier one, to
 * confirm the view before it answers LIMIT. */
bool vsr_protocol_awaits(const struct vsr *v, uint64_t round);
/* Whether count more entries may be accepted now. */
bool vsr_protocol_entry_room(const struct vsr *v, uint32_t count);
/* Whether the host reported room and not one entry may be accepted. */
bool vsr_protocol_short(const struct vsr *v);
/* Whether the primary is expected to send the entries past log_end again. */
bool vsr_protocol_cut(const struct vsr *v);
/* STORE, LOAD or ROOM is set in v->status.waiting: the replica stands aside
 * (decisions/stuck-disk-stands-aside). */
bool vsr_protocol_aside(const struct vsr *v);
/* The checkpoint module reports a CAPTURE that failed or a SNAPSHOT_SYNC that
 * ended RETRY, and each checkpoint it publishes, for VSR_WAITING_ROOM. */
void vsr_protocol_checkpoint_failed(struct vsr *v);
void vsr_protocol_checkpoint_published(struct vsr *v);

#endif
