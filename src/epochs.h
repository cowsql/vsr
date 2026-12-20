#ifndef VSR_EPOCHS_H
#define VSR_EPOCHS_H

#include "protocol.h"

struct vsr_epochs;
int vsr_epochs_size(const struct vsr_options *options, size_t *size,
                    size_t *alignment);
void vsr_epochs_init(struct vsr *v, void *memory, size_t size);
int vsr_epochs_event(struct vsr *v, const struct vsr_event *event,
                     uint32_t lease, bool *handled);
bool vsr_epochs_poll(struct vsr *v);
void vsr_epochs_complete(struct vsr *v, struct vsr_operation *operation,
                         const struct vsr_event *event, uint32_t lease);
uint64_t vsr_epochs_deadline(const struct vsr *v);
void vsr_epochs_stop(struct vsr *v);
void vsr_epochs_recovered(struct vsr *v);
/* A discovery adopted an epoch as TRANSFERRING for a member that owes a quorum
 * recovery, and started that recovery: what it brings is left to install. */
void vsr_epochs_discovered(struct vsr *v);
void vsr_epochs_normal(struct vsr *v);
/* A later epoch's descriptor waits for the old epoch's fence. */
void vsr_epochs_restart_changed(struct vsr *v);
bool vsr_epochs_publishing_history(const struct vsr *v);
bool vsr_epochs_waiting(const struct vsr *v);
/* A STEADY record is issued, and memory doesn't have the role it settles. */
bool vsr_epochs_settling(const struct vsr *v);
/* Adds to a hard state what the phase record of this module says, from its STORE
 * until memory takes it or a later epoch begins. */
void vsr_epochs_issued(const struct vsr *v, struct vsr_hard_state *hard);
void vsr_epochs_committed(struct vsr *v, const struct vsr_entry *entry);
void vsr_epochs_old_send_complete(struct vsr *v, uint64_t epoch, uint64_t peer);
bool vsr_epochs_apply_allowed(const struct vsr *v,
                              const struct vsr_entry *entry);
bool vsr_epochs_ready(const struct vsr *v, uint64_t target);

#endif
