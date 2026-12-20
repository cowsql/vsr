#ifndef VSR_CHECKPOINT_H
#define VSR_CHECKPOINT_H

#include "protocol.h"

/* This module owns extension tags [512,768). The extension allocator supplies
 * its one fixed subarena; snapshot data always remains in adapter-owned leases. */
struct vsr_checkpoint_state;
int vsr_checkpoint_size(const struct vsr_options *options, size_t *size,
                        size_t *alignment);
void vsr_checkpoint_init(struct vsr *v, void *memory, size_t size);
int vsr_checkpoint_event(struct vsr *v, const struct vsr_event *event,
                         uint32_t lease);
/* A peer asks for this replica's history. If the group names the peer full and
 * the published checkpoint is older than the epoch's boundary, an installed full
 * member takes one, changing view or not: the peer's own log may begin past what
 * an older one covers. */
void vsr_checkpoint_ask(struct vsr *v, uint64_t peer);
bool vsr_checkpoint_poll(struct vsr *v);
void vsr_checkpoint_complete(struct vsr *v, struct vsr_operation *operation,
                             const struct vsr_event *event, uint32_t lease);
uint64_t vsr_checkpoint_deadline(const struct vsr *v);
uint64_t vsr_checkpoint_min_sequence(const struct vsr *v);
void vsr_checkpoint_stop(struct vsr *v);

/* Offer owners must pin the local image until their immutable offer expires;
 * holding its payload lease alone does not preserve the adapter's snapshot. */
const struct vsr_checkpoint *vsr_checkpoint_published(const struct vsr *v,
                                                      uint32_t *lease);
/* Whether this replica can rebuild its application from what it published and
 * its own log: the image is here and on media, or none was published and the log
 * begins at op 1. */
bool vsr_checkpoint_rebuilds(const struct vsr *v);
bool vsr_checkpoint_pin(struct vsr *v, struct vsr_id id);
void vsr_checkpoint_unpin(struct vsr *v, struct vsr_id id);
/* Blocks local DROP, and a witness's TRIM and remote-anchor publication,
 * while an epoch donor obligation is outstanding. */
void vsr_checkpoint_guard(struct vsr *v, bool protected);

/* Recovery acquires an existing local hold on full replicas, and queues INSTALL
 * unless a later number must first vouch for the base. A witness records only
 * the remote anchor. The module retains the recovery
 * graph's lease. Completion is visible through busy/adoption_status below. */
bool vsr_checkpoint_recover(struct vsr *v,
                            const struct vsr_checkpoint *checkpoint,
                            uint32_t lease, uint32_t role, bool install);
/* Install a checkpoint for a transfer within the same history. RESTORE keeps
 * the continuous suffix; the transfer compares it and shared APPLY replays it.
 * NULL selects genesis INSTALL on a full replica and finishes at once on a
 * witness. AGAIN retains nothing and does not change the caller's state. */
int vsr_checkpoint_adopt(struct vsr *v, const struct vsr_checkpoint *checkpoint,
                         uint32_t lease, uint64_t peer, uint32_t role);
/* Install the base selected for a later restart number. Always RESTORE, even
 * when using the published checkpoint or no checkpoint. The commitment is
 * the base's op; the continuous suffix stays and must be compared. The old
 * history remains visible in status until the new history is installed. */
int vsr_checkpoint_restore_base(struct vsr *v,
                                const struct vsr_checkpoint *checkpoint,
                                uint32_t lease, uint64_t peer, uint32_t role);
/* Abandon a selected source. Unissued adoption is cancelled immediately;
 * issued FETCH/SYNC drains before releasing its fence. Once RESTORE was
 * submitted its publication/INSTALL must finish to keep both state bases
 * consistent. busy() therefore may remain true after cancellation. */
void vsr_checkpoint_cancel_adoption(struct vsr *v);
/* Carry the issued RESTORE's role until its install reaches memory. */
void vsr_checkpoint_issued(const struct vsr *v, struct vsr_hard_state *hard);
bool vsr_checkpoint_busy(const struct vsr *v);
/* Nothing under way moves the published checkpoint or the log's beginning. Under
 * the guard that stays so on a witness until an adoption. */
bool vsr_checkpoint_settled(const struct vsr *v);
/* An adoption is under way. Its RESTORE and its INSTALL leave the replica in the
 * role it began with. */
bool vsr_checkpoint_adopting(const struct vsr *v);
int vsr_checkpoint_adoption_status(const struct vsr *v);
/* Whether the host has no room for another entry and this full replica has
 * applied something that a checkpoint would let the log drop. A start or a
 * transfer that would go on with a full log waits while it is so. */
bool vsr_checkpoint_relief(const struct vsr *v);
/* Immutable indexed offers must not observe a safe store revision before its
 * checkpoint/log-bound metadata has been reconciled by the checkpoint poll. */
bool vsr_checkpoint_revision_ready(const struct vsr *v);

#endif /* VSR_CHECKPOINT_H */
