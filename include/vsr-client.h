#ifndef VSR_CLIENT_H
#define VSR_CLIENT_H

#include "vsr.h"

#include <stddef.h>
#include <stdint.h>

/*
 * VSR-CLIENT: sans-IO bookkeeping for a client of a VSR group.
 *
 * A client of this protocol has real logic and no I/O in it: it owns client
 * incarnations that are never reused, numbers requests monotonically with
 * one outstanding per incarnation, retries an uncertain outcome with the
 * identical body, follows NOT_PRIMARY to the advertised primary and adopts
 * the membership that comes with NEW_EPOCH, backs off on BUSY, and carries
 * the operation positions it has seen into causal reads. This header is
 * that logic and nothing else. It performs no I/O, reads no clock, draws no
 * randomness, and allocates nothing: the caller supplies an arena, passes
 * time as a parameter, chooses incarnation IDs, moves bytes over whatever
 * protocol it owns, and feeds back the struct vsr_reply it received. With
 * no I/O of its own, a test can drive it alone.
 *
 * Submission is always local to a node: the caller's server decodes its own
 * protocol and submits a struct vsr_request to its local replica. The
 * identity in that request must nevertheless be the REMOTE client's, which
 * is why this bookkeeping lives at the remote end: if node Y submits a
 * request and crashes before replying, the client's retry at the new
 * primary is deduplicated only when it carries the same incarnation and
 * number that Y submitted.
 *
 * Retention consequence: the cluster keeps the latest completed result of
 * every incarnation forever (see vsr.h, struct vsr_client_record). Each
 * incarnation therefore costs one permanent record. Open lanes once, when
 * the client process starts, and keep them for its lifetime; never open a
 * lane per request.
 *
 * A LANE is one incarnation with its own counter and at most one request in
 * flight. Requests on one lane complete in order; requests on different
 * lanes have no mutual ordering, which is the only way to pipeline.
 *
 * One owner calls every function on a client; no reentrancy. All times are
 * nanoseconds in one monotonic domain chosen by the caller, below
 * VSR_NO_DEADLINE. Reserved fields must be zero.
 */

#define VSR_CLIENT_API_VERSION 1u
#define VSR_CLIENT_STATE_VERSION 2u /* Export format, see vsr_client_export. */
#define VSR_CLIENT_NO_LANE UINT32_MAX

struct vsr_client;

/*
 * Positive fixed capacities. members, at most VSR_MAX_MEMBERS, bounds the
 * copied membership. A reply carrying a larger one within the cap is still
 * interpreted, but its membership is not copied. If acted on, the reply can
 * still update the topology and restart number, and vsr_client_reply
 * reports ELIMIT with a valid outcome.
 * A membership above VSR_MAX_MEMBERS is malformed: EINVAL. seed, when
 * non-NULL, is copied as the initial topology hint with an unknown primary.
 * Backoff after BUSY is deterministic: backoff_ns doubled per consecutive BUSY
 * on that lane, capped at backoff_max_ns; add jitter outside if you want it.
 * request_timeout_ns bounds one attempt.
 */
struct vsr_client_options {
    const struct vsr_membership *seed;
    uint32_t lanes;
    uint32_t members;
    uint64_t request_timeout_ns; /* Nonzero. */
    uint64_t backoff_ns;         /* Nonzero. */
    uint64_t backoff_max_ns;     /* >= backoff_ns. */
    uint32_t cache_line_bytes;   /* Power of two; 0 selects 64. */
    uint32_t reserved;
};

/* Arena requirement. No allocation. Returns OK, EINVAL (members above
 * VSR_MAX_MEMBERS included), or ELIMIT. */
int vsr_client_layout(const struct vsr_client_options *options,
                      struct vsr_layout *layout);
/* Copies options and seed; memory stays fixed and owned by the caller until
 * the client is abandoned. There is nothing to deinitialize. Returns OK,
 * EINVAL, or ELIMIT; on error *out is NULL, except that an out inside memory
 * (EINVAL) is not written. */
int vsr_client_init(void *memory, size_t size,
                    const struct vsr_client_options *options,
                    struct vsr_client **out);

/* -------------------------------------------------------------------------
 * Lanes
 * ---------------------------------------------------------------------- */

enum vsr_client_lane_state {
    VSR_CLIENT_LANE_CLOSED,
    VSR_CLIENT_LANE_IDLE,     /* No request in flight. */
    VSR_CLIENT_LANE_PENDING,  /* An attempt is outstanding until deadline. */
    VSR_CLIENT_LANE_WAITING,  /* Backing off; retry after deadline. */
    VSR_CLIENT_LANE_DETACHED, /* Imported pending request without its body:
                                 needs vsr_client_resume or a query. */
    VSR_CLIENT_LANE_QUERYING  /* A client query for the pending number is
                                 outstanding. */
};

/*
 * Opens a lane for a NEW incarnation the caller guarantees unique across
 * every client that ever used the cluster; next_number is its first request
 * number, nonzero and below UINT64_MAX. Returns OK and sets *lane, ELIMIT
 * when every lane is open, or EINVAL for a zero incarnation, a bad
 * next_number, or an incarnation already open on a lane of this client in
 * any state. A lane may be closed only while IDLE (EBUSY otherwise); its
 * incarnation is then retired and must never be opened again, which only
 * the caller can ensure: the client forgets a closed incarnation.
 */
int vsr_client_open(struct vsr_client *client, struct vsr_id incarnation,
                    uint64_t next_number, uint32_t *lane);
int vsr_client_close(struct vsr_client *client, uint32_t lane);

struct vsr_client_lane_status {
    struct vsr_id incarnation;
    uint64_t next_number;    /* Number the next vsr_client_begin will use. */
    uint64_t pending_number; /* Number in flight, or zero. */
    uint64_t deadline_ns;    /* Attempt or backoff deadline; NO_DEADLINE. */
    uint64_t replica;        /* Target of the current attempt, or none. */
    uint32_t state;          /* enum vsr_client_lane_state */
    uint32_t attempts;       /* Attempts made for the pending request. */
    uint32_t busy_streak;    /* Consecutive BUSY replies, drives backoff. */
    uint32_t reserved;
};

void vsr_client_lane_status(const struct vsr_client *client, uint32_t lane,
                            struct vsr_client_lane_status *status);

/* -------------------------------------------------------------------------
 * Requests
 *
 * The body is caller-owned and immutable by reference until the request is
 * DONE or FAILED: a vsr_blob for COMMAND, a vsr_membership for RECONFIGURE,
 * a vsr_check_epoch for CHECK_EPOCH; NOOP is not a client request. The
 * attempt's request is what the caller must transmit: identity, routing
 * epoch, type and body pointer. replica is the advertised primary; when that
 * is unknown, the next known member in ID order after the lane's previous
 * target, whose NOT_PRIMARY reply will name the primary; VSR_NO_REPLICA only
 * when no membership is known, and then any node may be tried. Every
 * attempt of one request carries the same identity, type and body; only
 * request.epoch follows redirects, exactly as vsr.h requires.
 * ---------------------------------------------------------------------- */

struct vsr_client_attempt {
    struct vsr_request request;
    uint64_t replica;     /* Where to send it, or VSR_NO_REPLICA. */
    uint64_t deadline_ns; /* Report to vsr_client_time at or after this. */
    uint32_t lane;
    uint32_t attempt; /* 1 for the first attempt of a request. */
};

/* EBUSY while the lane is not IDLE; EINVAL for a bad lane, type or body (a
 * body above VSR_MAX_SPANS spans or VSR_MAX_MEMBERS members included);
 * ELIMIT when the lane's counter is exhausted: UINT64_MAX - 1 is the last
 * request number vsr.h accepts, after which next_number reads UINT64_MAX and
 * the lane can only be closed. Nothing changes on error. */
int vsr_client_begin(struct vsr_client *client, uint32_t lane, uint32_t type,
                     const void *body, uint64_t now_ns,
                     struct vsr_client_attempt *attempt);

enum vsr_client_action {
    VSR_CLIENT_IGNORE, /* Stale or duplicate reply; nothing changed, except
                          that vsr_client_queried returns a QUERYING lane to
                          DETACHED. */
    VSR_CLIENT_DONE,   /* The reply passed in is the final answer; for a
                          COMMAND its result is in reply.result. */
    VSR_CLIENT_RETRY,  /* Send attempt.request to attempt.replica now. */
    VSR_CLIENT_WAIT,   /* Do nothing until deadline_ns, then call
                          vsr_client_time. */
    VSR_CLIENT_FAILED  /* Terminal: status names the reply status. The lane
                          is IDLE again. After INVALID or LIMIT the request
                          will never execute; after STALE_REQUEST it will
                          not execute again, but it may have executed, so
                          the caller must not resubmit it, and the lane
                          refuses vsr_client_begin with EINVAL until it is
                          closed and a fresh incarnation opened; the mark
                          is in-memory only, an exported image does not
                          carry it, so close such a lane before exporting. */
};

struct vsr_client_outcome {
    uint32_t action; /* enum vsr_client_action */
    uint32_t lane;
    uint32_t status;      /* FAILED: enum vsr_reply_status of the reply. */
    uint32_t restart;     /* Newly learned restart number, or zero. */
    uint64_t deadline_ns; /* WAIT: when to call vsr_client_time. */
    struct vsr_client_attempt attempt; /* RETRY: the next attempt. */
};

/*
 * Interprets a reply for a lane. OK with EXECUTED completes the request and
 * records (VSR_VIEW_RESTART(reply.view), reply.op) as an observed position.
 * NOT_PRIMARY records the advertised primary and membership and yields
 * RETRY there. NEW_EPOCH adopts the returned membership and its epoch,
 * then RETRY with the new routing epoch. BUSY yields WAIT with the lane's backoff. INVALID, LIMIT and
 * STALE_REQUEST are FAILED; after STALE_REQUEST the lane's counter is behind
 * a number the cluster already saw, so the caller should close the lane and
 * open a fresh incarnation. A reply for another incarnation or number than
 * the pending one, or for a lane that is neither PENDING nor WAITING, is
 * IGNORE. CLIENT_STATE and CLIENT_UNKNOWN belong to vsr_client_queried;
 * TIMEOUT and RESTARTED belong to reads and are IGNORE here.
 * Every reply acted on, including a retry, wait or failure, reports a
 * newly learned restart number in outcome.restart if its view carries a
 * greater one than the client knew. This means earlier writes may be gone.
 * IGNORE and subsequent replies with that or an earlier number report zero.
 * An earlier restart's op is not recorded, even if the client has yet to
 * see a position in the latest restart.
 * A NOT_PRIMARY is weighed against what the client knows: one from an older
 * view than the client's does not move the primary. It yields WAIT for
 * backoff_ns when afterwards no primary is known, and IGNORE, left to the
 * attempt's timeout, when that primary is the attempt's own target in its
 * epoch. A NEW_EPOCH that leaves the routing epoch at the attempt's (a
 * lagging replica, or a reply with no membership) yields WAIT for backoff_ns
 * and forgets that replica as primary; once the routing epoch has moved past
 * the attempt's, by this reply, another lane's or a hint, it yields RETRY
 * with it. One carrying the attempt's own epoch cannot answer this attempt,
 * so it is a late or duplicated answer to an earlier one and is IGNORE.
 * Only a PENDING lane follows redirects and BUSY; a WAITING lane still
 * accepts the final statuses. Returns OK, ELIMIT when a membership within
 * VSR_MAX_MEMBERS could not be copied (outcome still valid), or EINVAL (a
 * membership above VSR_MAX_MEMBERS included).
 */
int vsr_client_reply(struct vsr_client *client, uint32_t lane,
                     const struct vsr_reply *reply, uint64_t now_ns,
                     struct vsr_client_outcome *outcome);

/*
 * Expires attempts and ends backoffs. Returns 1 and one outcome (RETRY) for
 * the earliest lane whose deadline is at or before now_ns, 0 when none is
 * due; call until it returns 0. An expired attempt retries at the current
 * primary if known, else at the next known member in ID order, so a dead
 * primary is eventually bypassed by a NOT_PRIMARY from a live backup; an
 * attempt that expires at the advertised primary makes the primary unknown
 * until a reply names one again. EINVAL for NULL arguments or a now_ns of
 * VSR_NO_DEADLINE.
 */
int vsr_client_time(struct vsr_client *client, uint64_t now_ns,
                    struct vsr_client_outcome *outcome);
/* Earliest lane deadline, or VSR_NO_DEADLINE; arm a timer for it. */
uint64_t vsr_client_deadline(const struct vsr_client *client);

/*
 * Resolving an uncertain request without its body. After import, a lane
 * whose request was pending is DETACHED. vsr_client_resume reattaches the
 * identical body and yields a RETRY attempt. Alternatively vsr_client_query
 * gives the incarnation to submit as a CLIENT_QUERY (vsr.h) and moves the
 * lane to QUERYING; vsr_client_queried interprets the CLIENT_STATE or
 * CLIENT_UNKNOWN reply: DONE if it reports the pending number as EXECUTED
 * (result in reply.result), FAILED with STALE_REQUEST if a later number is
 * known, otherwise RETRY-less IGNORE with the lane back to DETACHED, since a
 * query is local knowledge only and cannot prove the request never ran.
 * DONE records the position and DONE and FAILED report a newly learned
 * restart just as vsr_client_reply does. A caller that cannot supply the
 * body and gets IGNORE must treat the outcome as unknown, close nothing,
 * and open a fresh incarnation for new work.
 * resume and query return EINVAL unless the lane is DETACHED or QUERYING.
 */
int vsr_client_resume(struct vsr_client *client, uint32_t lane,
                      const void *body, uint64_t now_ns,
                      struct vsr_client_attempt *attempt);
int vsr_client_query(struct vsr_client *client, uint32_t lane,
                     struct vsr_id *incarnation, uint64_t *replica);
int vsr_client_queried(struct vsr_client *client, uint32_t lane,
                       const struct vsr_reply *reply, uint64_t now_ns,
                       struct vsr_client_outcome *outcome);

/* -------------------------------------------------------------------------
 * Topology and reads
 * ---------------------------------------------------------------------- */

struct vsr_client_status {
    uint64_t epoch;       /* Routing epoch used for new requests. */
    uint64_t primary;     /* Advertised primary, or VSR_NO_REPLICA. */
    uint64_t min_op;      /* Op of the greatest position observed. */
    uint32_t restart;     /* Latest restart number known. */
    uint32_t min_restart; /* Restart number under which min_op was seen. */
    uint32_t lanes;       /* Open lanes. */
    uint32_t busy;        /* Lanes not IDLE. */
    const struct vsr_membership *membership; /* Copy in the arena, or NULL;
                                                borrowed until the next
                                                mutating call. */
};

void vsr_client_get_status(const struct vsr_client *client,
                           struct vsr_client_status *status);

/*
 * Out-of-band topology hint, for example from discovery or another client.
 * membership is copied when non-NULL and its epoch is not older than the
 * current one; an older one is ignored with its primary. A newer epoch starts
 * afresh with the hint's primary, VSR_NO_REPLICA leaving it unknown.
 * Otherwise primary, unless VSR_NO_REPLICA, is set only while no reply has
 * reported one in the current epoch, and VSR_NO_REPLICA keeps the primary
 * held. A primary must be a full member of membership, or of the held one
 * when membership is NULL. Returns OK, ELIMIT when the membership exceeds
 * capacity, or EINVAL.
 */
int vsr_client_learn(struct vsr_client *client,
                     const struct vsr_membership *membership, uint64_t primary);

/*
 * Reads are not requests: the caller carries them in its own protocol to a
 * node, which submits a VSR_EVENT_READ locally and answers on its own. This
 * bookkeeping supplies the barrier and the target. LINEARIZABLE targets the
 * primary (VSR_NO_REPLICA when unknown, in which case the caller must first
 * learn it, for example through any request's reply). CAUSAL targets full
 * members round-robin in ID order and sets (restart, min_op) to the greatest
 * position observed, comparing restart numbers before ops. This gives it
 * read-your-writes and monotonic reads as long as that history survives, but
 * not linearizability across clients. Learning a restart number alone does
 * not replace the position. deadline_ns is copied into the barrier.
 *
 * After a successful read, pass the fence's view and applied position to
 * vsr_client_observe. On VSR_REPLY_RESTARTED, inform the user that the
 * requested position may be gone. Read again once an observation or a
 * completed request gives a position in the new history, or explicitly
 * retry with barrier.min_op set to zero to read without that dependency.
 */
int vsr_client_read(struct vsr_client *client, uint32_t consistency,
                    uint64_t deadline_ns, struct vsr_read_barrier *barrier,
                    uint64_t *replica);
/* Records an applied position under the fence's restart number, unless it
 * is from an earlier restart than the client knows. Returns the new restart
 * number if it is greater than the latest known, otherwise zero. A NULL
 * client or a view or applied value of UINT64_MAX has no effect. */
uint32_t vsr_client_observe(struct vsr_client *client, uint64_t view,
                            uint64_t applied);
/* Op of the greatest observed or imported (restart number, op) pair.
 * Use status.min_restart for its restart number. */
uint64_t vsr_client_min_op(const struct vsr_client *client);

/* -------------------------------------------------------------------------
 * Persistence
 *
 * Export writes an opaque, versioned image of the bookkeeping: lanes with
 * incarnations, counters and pending identities, the topology, the latest
 * restart number, and the (min_restart, min_op) position.
 * Pending bodies are not included; they are the caller's. Persisting this
 * image after every vsr_client_begin, and importing it on restart, is what
 * allows resuming an incarnation and resolving a request that was in flight
 * across the restart. A caller that does not persist must open fresh
 * incarnations after a restart and accept that the outcome of any request
 * in flight at the crash is unknown: the cluster may or may not have
 * executed it, and a new incarnation cannot ask.
 * ---------------------------------------------------------------------- */

size_t vsr_client_export_size(const struct vsr_client *client);
/* Returns OK; ELIMIT with *written = the required size when size is short,
 * so bytes NULL and size 0 asks for the size; EINVAL with *written = 0 for a
 * NULL buffer or one that overlaps the client's arena, and EINVAL for a NULL
 * client or written. */
int vsr_client_export(const struct vsr_client *client, void *bytes, size_t size,
                      size_t *written);
/* Only into a client with no open lane, initialized with enough lanes for
 * the image's lane indexes and enough members for its membership. Lanes with
 * a pending request come back DETACHED, at their exported lane indexes. The
 * image's topology replaces the client's unless the client already holds a
 * newer epoch. The latest known restart number and the position pair each
 * become the greater of the two, independently. Returns OK, EINVAL for a
 * malformed image or any other version (even one that would not fit),
 * ELIMIT when capacities do not fit, or EBUSY when lanes are open. On error
 * nothing changes. */
int vsr_client_import(struct vsr_client *client, const void *bytes,
                      size_t size);

#endif /* VSR_CLIENT_H */
