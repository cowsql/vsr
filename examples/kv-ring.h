#ifndef KV_RING_H
#define KV_RING_H

#include "vsr-io.h"

#include <stdbool.h>

struct kv_ring;

/* The server is the sole issuer. Only a setup ENOSYS or EPERM sets *no_ring. */
int kv_ring_open(struct kv_ring **out, uint32_t file_slots,
                 uint32_t buffer_regions, bool *no_ring);
struct vsr_io_registrar kv_ring_registrar(struct kv_ring *ring);

/* Publish an entire batch in order; count must not exceed room. */
uint32_t kv_ring_room(const struct kv_ring *ring);
void kv_ring_publish(struct kv_ring *ring, const struct vsr_io_sqe *records,
                     uint32_t count);
uint32_t kv_ring_reap(struct kv_ring *ring, struct vsr_io_cqe *out,
                      uint32_t capacity);

/* Submit pending entries and wait for progress up to an absolute monotonic
 * deadline (or VSR_NO_DEADLINE). Zero asks the caller to reap or try again;
 * a short enter that cuts a linked chain is fatal, not retryable. */
int kv_ring_enter(struct kv_ring *ring, uint64_t deadline_ns);

/* Consume the SQ before cancelling. Cancellation may post completions but
 * does not reap them; -EBUSY may mean an unconsumed SQ or CQ pressure. */
int kv_ring_cancel(struct kv_ring *ring);

/* Finish registrar calls and collect all final completions before closing.
 * Close releases resources only; it does not make live I/O storage safe. */
void kv_ring_close(struct kv_ring *ring);

#endif
