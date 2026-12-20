# Passive kit, part 1: shared C surface

In `include/vsr-io.h`, beside the owning executor. The incomplete public kit type is `struct vsr_io_ring`. Use the existing `struct vsr_io_need`, `struct vsr_io_sqe`, `struct vsr_io_cqe`, `struct vsr_io_executor` and `vsr_io_options.executor`. Do not change their ABI. `struct io_uring_sqe` and `struct io_uring_cqe` have file-scope forward declarations here; no kernel include.

```c
struct vsr_io_ring_options {
    int ring_fd; /* ordinary ring descriptor */
    struct io_uring_sqe *sqes;
    uint32_t sq_entries;
    uint32_t cq_entries;
    uint32_t file_slots;
    uint32_t buffer_regions;
};
int vsr_io_ring_layout(const struct vsr_io_ring_options *options,
                       struct vsr_io_need *need);
int vsr_io_ring_init(void *memory, size_t size,
                     const struct vsr_io_ring_options *options,
                     struct vsr_io_ring **out);
void vsr_io_ring_prep(struct vsr_io_ring *kit, const struct vsr_io_sqe *record,
                      struct io_uring_sqe *sqe);
void vsr_io_ring_cqe(struct vsr_io_ring *kit, const struct io_uring_cqe *cqe,
                     struct vsr_io_cqe *record);
struct vsr_io_executor vsr_io_ring_registrar(struct vsr_io_ring *kit);
```

Layout sizes the kit from actual entry counts, without imposing the owning executor’s setup choices (e.g. minimum CQ:SQ ratio); its validation is of sizing, not ring capabilities. Init checks caller storage and arguments, initializes its tables but performs no OS interaction. Both return `VSR_OK`, `VSR_EINVAL` or `VSR_ELIMIT` as for library layouts. No kit deinit: it borrows the fd, SQEs and sparse tables; finish engine teardown and outstanding kit work before reusing storage. Prep takes a pointer to the final mapped SQE, not a local SQE for copying: auxiliaries have SQ-slot lifetimes. Translate an incoming CQE only once. The registrar has only the three callbacks in the part 1 goal. Engine-only change documents the reduced callback requirements on engine entry points; kit change owns declarations and the caller-ring contract.
