/* Compile-only check: vsr-io.h works after liburing, when installed. */
#define _GNU_SOURCE
#include "config.h"

#if __has_include(<liburing.h>)
#include <liburing.h>
#endif

#include "vsr-io.h"

#if __has_include(<liburing.h>)
_Static_assert(_Generic(&vsr_io_ring_cqe,
                   void (*)(struct vsr_io_ring *, const struct io_uring_cqe *,
                            struct vsr_io_cqe *): 1,
                   default: 0),
               "kit uses liburing's CQE tag");
#endif
