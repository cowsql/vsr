#ifndef VSR_TRANSITION_H
#define VSR_TRANSITION_H

#include "protocol.h"

struct vsr_transition;
int vsr_transition_size(const struct vsr_options *options, size_t *size,
                        size_t *alignment);
void vsr_transition_init(struct vsr *v, void *memory, size_t size);
void vsr_transition_observe_restart(struct vsr *v,
                                    const struct vsr_message *message);
bool vsr_transition_publishing_history(const struct vsr *v);
bool vsr_transition_notifies(const struct vsr *v);
bool vsr_transition_epoch_history(const struct vsr *v,
                                  struct vsr_hard_state *hard);
void vsr_transition_epoch_history_safe(struct vsr *v);
int vsr_transition_event(struct vsr *v, const struct vsr_event *event,
                         uint32_t lease, bool *handled);
bool vsr_transition_poll(struct vsr *v);
void vsr_transition_complete(struct vsr *v, struct vsr_operation *operation,
                             const struct vsr_event *event, uint32_t lease);
uint64_t vsr_transition_deadline(const struct vsr *v);
void vsr_transition_stop(struct vsr *v);
bool vsr_transition_boot_loaded(struct vsr *v,
                                const struct vsr_recovered *recovered,
                                uint32_t lease);
bool vsr_transition_boot_missing(struct vsr *v);
bool vsr_transition_apply_allowed(const struct vsr *v);
uint64_t vsr_transition_min_sequence(const struct vsr *v);
/* Whether a replica without room may capture now: not while a start or a
 * transfer is under way, but where it waits for that checkpoint. */
bool vsr_transition_capture_allowed(const struct vsr *v);

/* Answers a peer of an earlier epoch with this one's NEW_EPOCH. One answer waits
 * at a time, and a later one replaces it: the peer asks again. */
void vsr_transition_redirect(struct vsr *v, uint64_t peer);
bool vsr_transition_epoch_fence(struct vsr *v);
bool vsr_transition_epoch(struct vsr *v, uint64_t peer, uint64_t boundary);
bool vsr_transition_epoch_recover(struct vsr *v);
bool vsr_transition_busy(const struct vsr *v);
/* Less than busy: a start or a transfer, not a round that selects one. */
bool vsr_transition_installing(const struct vsr *v);
/* Whether a transfer compares or stores a chunk: a tail doesn't move then. */
bool vsr_transition_storing(const struct vsr *v);
/* Whether a transfer stands still since there is no room for the next entry. */
bool vsr_transition_starves(const struct vsr *v);
/* What every hard state records as recovery_owed. */
uint32_t vsr_transition_recovery_owed(const struct vsr *v);
/* Adds to a hard state what the NORMAL record of this module says, from its
 * STORE until the replica enters NORMAL or another round begins. */
void vsr_transition_issued(const struct vsr *v, struct vsr_hard_state *hard);
void vsr_transition_epoch_entered(struct vsr *v);
void vsr_transition_hard(struct vsr *v, struct vsr_hard_state *hard);

#endif
