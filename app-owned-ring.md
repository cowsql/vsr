# Notes: the application owns the ring (exploration, not agreed yet)

Scratch patch against 09c4403. kv creates the ring with liburing, registers the
sparse tables, submits, waits and reaps. vsr fills one SQE per record and reads
CQEs. `examples/kv-loopback` passes; submit, reap and wake on vsr's side abort.
A spike: no error handling worth keeping, and the old executor is still there.

Side finding, in unmodified kv too: a lone client's every request takes one
heartbeat (50 ms at heartbeat_ns 50 ms; several clients: slow ones 20 ms at 20).
Cause unknown.

```diff
--- spike/include/vsr-io.h	2026-12-19 01:10:24.000000000 +0000
+++ spike2/include/vsr-io.h	2026-12-20 14:43:06.543908593 +0000
@@ -351,6 +351,15 @@
  * completes during the kernel's asynchronous teardown, into the record's
  * buffers: see such records complete before calling this. */
 void vsr_io_uring_deinit(struct vsr_io_executor *executor);
+struct io_uring_sqe;
+struct io_uring_cqe;
+int vsr_io_uring_adopt(void *memory, size_t size,
+                       const struct vsr_io_uring_options *options, int fd,
+                       struct io_uring_sqe *sqes, struct vsr_io_executor *out);
+void vsr_io_uring_prep(struct vsr_io_executor *ex, const struct vsr_io_sqe *r,
+                       struct io_uring_sqe *sqe);
+void vsr_io_uring_cqe(struct vsr_io_executor *ex, const struct io_uring_cqe *c,
+                      struct vsr_io_cqe *out);
 /* The ring descriptor, readable when completions are pending, for callers
  * that embed the loop in epoll or another ring's EPOLL_WAIT. */
 int vsr_io_uring_fd(const struct vsr_io_executor *executor);
--- spike/src/io/uring.c	2026-12-19 01:10:24.000000000 +0000
+++ spike2/src/io/uring.c	2026-12-20 14:43:06.533221837 +0000
@@ -2378,3 +2378,100 @@
     uring = executor->ctx;
     return uring->ring.fd;
 }
+
+/* ---- SPIKE: the application's ring; vsr only translates. ---- */
+static int no_submit(void *c, const struct vsr_io_sqe *s, uint32_t n,
+                     uint32_t *t, uint32_t w, uint64_t m, uint64_t d)
+{
+    (void)c; (void)s; (void)n; (void)t; (void)w; (void)m; (void)d;
+    abort();
+}
+static uint32_t no_reap(void *c, struct vsr_io_cqe *q, uint32_t n)
+{
+    (void)c; (void)q; (void)n;
+    abort();
+}
+static int no_table(void *c, uint32_t n)
+{
+    (void)c; (void)n;
+    abort();
+}
+static void no_wake(void *c)
+{
+    (void)c;
+    abort();
+}
+static const struct vsr_io_executor_ops passive_ops = {
+    .now = uring_now, .random = uring_random, .submit_and_wait = no_submit,
+    .reap = no_reap, .register_files = no_table,
+    .update_file = uring_update_file, .register_buffers = no_table,
+    .update_buffer = uring_update_buffer, .buffer_ring = uring_buffer_ring,
+    .provide = uring_provide, .wake = no_wake};
+
+int vsr_io_uring_adopt(void *memory, size_t size,
+                       const struct vsr_io_uring_options *options, int fd,
+                       struct io_uring_sqe *sqes, struct vsr_io_executor *out)
+{
+    struct uring_plan layout;
+    struct vsr_io_uring *uring = memory;
+    unsigned char *base = memory;
+
+    if (plan(options, &layout) != VSR_OK || size < layout.total) {
+        return -EINVAL;
+    }
+    memset(memory, 0, layout.total);
+    uring->options = *options;
+    uring->ring.fd = fd;
+    uring->ring.enter_fd = fd;
+    uring->ring.sqes = sqes;
+    uring->wake_fd = -1;
+    uring->buffers = (void *)(base + layout.buffers);
+    uring->groups = (void *)(base + layout.groups);
+    uring->directs = (void *)(base + layout.directs);
+    uring->directs_capacity = options->cq_entries;
+    for (uint32_t i = 0; i < uring->directs_capacity; ++i) {
+        uring->directs[i].slot = -1;
+    }
+    uring->timespecs = (void *)(base + layout.timespecs);
+    uring->msghdrs = (void *)(base + layout.msghdrs);
+    uring->table_entries = layout.sq_ring;
+    uring->files_registered = options->file_slots;
+    uring->buffers_registered = options->buffer_regions;
+    out->ops = &passive_ops;
+    out->ctx = uring;
+    return 0;
+}
+
+/* One record, one SQE. */
+void vsr_io_uring_prep(struct vsr_io_executor *ex, const struct vsr_io_sqe *r,
+                       struct io_uring_sqe *sqe)
+{
+    struct vsr_io_uring *uring = ex->ctx;
+    int rc;
+
+    if (r->opcode == VSR_IO_SQE_PROVIDE) {
+        rc = uring_provide(uring, r->buffer_group, r->addr, r->length);
+        inject_result(sqe, r, rc, false);
+        if (rc == 0) {
+            sqe->flags |= IOSQE_CQE_SKIP_SUCCESS;
+        }
+    } else if (r->opcode == VSR_IO_SQE_GETDENTS) {
+        inject_result(sqe, r, list_directory(r), false);
+    } else {
+        rc = vsr_io_uring_translate(uring, r, sqe);
+        if (rc != 0) {
+            inject_result(sqe, r, rc, (r->flags & VSR_IO_SQE_LINK) != 0);
+        }
+    }
+}
+
+void vsr_io_uring_cqe(struct vsr_io_executor *ex, const struct io_uring_cqe *c,
+                      struct vsr_io_cqe *out)
+{
+    struct vsr_io_uring *uring = ex->ctx;
+
+    vsr_io_uring_reap_one(c, out);
+    if (uring->directs_count > 0) {
+        resolve_direct(uring, out);
+    }
+}
--- spike/examples/kv-server.c	2026-12-20 14:46:15.144351683 +0000
+++ spike2/examples/kv-server.c	2026-12-20 14:43:06.543340921 +0000
@@ -5,6 +5,7 @@
 
 #include "kv-app.h"
 #include "kv-connections.h"
+#include <liburing.h>
 #include "vsr-io.h"
 
 #include <errno.h>
@@ -135,7 +136,9 @@
     struct vsr_io_region replica_memory;
     struct vsr_io_region tail_memory;
 
-    struct vsr_io_executor ring; /* ops is NULL without one. */
+    struct vsr_io_executor ring;
+    struct io_uring uring;
+    bool uring_open;
     struct vsr_io *io;
     struct vsr_io_replica *replica; /* NULL once detached. */
 
@@ -640,34 +643,38 @@
     struct vsr_io_uring_options options;
     struct vsr_io_need need;
     struct vsr_io_region memory;
+    struct io_uring_params params;
     int rc;
 
+    memset(&params, 0, sizeof(params));
+    params.flags = IORING_SETUP_SINGLE_ISSUER | IORING_SETUP_SUBMIT_ALL |
+                   IORING_SETUP_CQSIZE | IORING_SETUP_DEFER_TASKRUN;
+    params.cq_entries = 256;
+    rc = io_uring_queue_init_params(64, &s->uring, &params);
+    if (!started("the ring", rc)) {
+        return KV_FAILED;
+    }
+    s->uring_open = true;
+    if (!started("files", io_uring_register_files_sparse(&s->uring, FILE_SLOTS)) ||
+        !started("buffers", io_uring_register_buffers_sparse(&s->uring, 2))) {
+        return KV_FAILED;
+    }
     memset(&options, 0, sizeof(options));
     options.sq_entries = 64;
     options.cq_entries = 256;
     options.file_slots = FILE_SLOTS;
-    options.buffer_regions = 2; /* The pool and the tail ring. */
+    options.buffer_regions = 2;
     options.sqpoll_cpu = UINT32_MAX;
     if (!started("the ring", vsr_io_uring_layout(&options, &need)) ||
         !allocate(&need, &memory)) {
         return KV_FAILED;
     }
     s->ring_memory = memory.base;
-    rc = vsr_io_uring_init(memory.base, memory.size, &options, &s->ring);
-    if (rc == -ENOSYS || rc == -EPERM) {
-        kv_log("failed: this machine can't make an io_uring: %s",
-               strerror(-rc));
-        return KV_NO_RING;
-    }
-    if (!started("the ring", rc) ||
-        !started("the ring's files", s->ring.ops->register_files(
-                                         s->ring.ctx, options.file_slots)) ||
-        !started("the ring's buffers",
-                 s->ring.ops->register_buffers(s->ring.ctx,
-                                               options.buffer_regions))) {
-        return KV_FAILED;
-    }
-    return KV_DONE;
+    return started("adopt", vsr_io_uring_adopt(memory.base, memory.size,
+                                               &options, s->uring.ring_fd,
+                                               s->uring.sq.sqes, &s->ring))
+               ? KV_DONE
+               : KV_FAILED;
 }
 
 static struct vsr_io_address peer_address(const struct sockaddr_in *address)
@@ -836,11 +843,84 @@
  * The process
  * ---------------------------------------------------------------------- */
 
+static int loop(struct server *s)
+{
+    struct vsr_io_op ops[32];
+    struct vsr_io_event events[64];
+    struct vsr_io_sqe records[32];
+
+    for (;;) {
+        uint64_t at = now(s);
+        uint64_t deadline;
+        uint64_t mine;
+        uint32_t count = 0;
+        uint32_t added = 0;
+        uint32_t flags;
+        uint32_t k;
+        uint32_t m;
+        unsigned head;
+        unsigned seen = 0;
+        struct io_uring_cqe *cqe;
+        struct vsr_io_stats stats;
+        struct __kernel_timespec ts;
+        int rc;
+
+        io_uring_for_each_cqe(&s->uring, head, cqe) {
+            struct vsr_io_cqe record;
+
+            vsr_io_uring_cqe(&s->ring, cqe, &record);
+            if (VSR_IO_OWNER(record.user_data) == OWNER_ENGINE) {
+                (void)vsr_io_complete(s->io, &record, 1);
+            } else {
+                hook_complete(s, &record);
+            }
+            seen++;
+        }
+        io_uring_cq_advance(&s->uring, seen);
+        do {
+            uint32_t taken = 0;
+
+            k = 0;
+            flags = 0;
+            (void)vsr_io_poll(s->io, at, ops, 32, &k, &flags);
+            m = hook_step(s, ops, k, events, 64);
+            rc = vsr_io_submit(s->io, events, m, &taken);
+            if (taken != m) {
+                kv_log("SPIKE: %u of %u events taken, %d", taken, m, rc);
+                abort();
+            }
+        } while (k > 0 || m > 0 || (flags & VSR_IO_POLL_MORE) != 0);
+        (void)vsr_io_prepare(s->io, at, records, 32, &count, &deadline);
+        mine = hook_prepare(s, records + count, 32 - count, &added);
+        count += added;
+        deadline = mine < deadline ? mine : deadline;
+        vsr_io_get_stats(s->io, &stats);
+        if (stats.failure != 0) {
+            return stats.failure;
+        }
+        if (stats.closed && s->replica == NULL && count == 0) {
+            return 0;
+        }
+        for (uint32_t i = 0; i < count; ++i) {
+            vsr_io_uring_prep(&s->ring, &records[i],
+                              io_uring_get_sqe(&s->uring));
+        }
+        at = now(s);
+        at = deadline > at ? deadline - at : 0;
+        ts.tv_sec = (long long)(at / 1000000000u);
+        ts.tv_nsec = (long long)(at % 1000000000u);
+        rc = io_uring_submit_and_wait_timeout(
+            &s->uring, &cqe, 1, deadline == VSR_NO_DEADLINE ? NULL : &ts, NULL);
+        if (rc < 0 && rc != -ETIME && rc != -EINTR && rc != -EAGAIN &&
+            rc != -EBUSY) {
+            return rc;
+        }
+    }
+}
+
 static void run(struct server *s)
 {
-    struct vsr_io_hooks hooks = {s, hook_complete, hook_step, hook_prepare,
-                                 hook_refused};
-    int rc = vsr_io_run(s->io, &hooks);
+    int rc = loop(s);
 
     if (rc == VSR_OK) {
         rc = vsr_io_deinit(s->io);
@@ -869,7 +949,9 @@
     }
     /* The ring goes first: it cancels what is in flight, the server's own
      * records included, and lets go of the memory. */
-    vsr_io_uring_deinit(&s->ring);
+    if (s->uring_open) {
+        io_uring_queue_exit(&s->uring);
+    }
     kv_connections_close(&s->connections);
     if (s->signal_fd >= 0) {
         (void)close(s->signal_fd);
```
