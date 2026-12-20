/* Compile-only check: vsr-io.h can precede the system's io_uring UAPI. */
#include "config.h"

#include "vsr-io.h"

#ifdef LINUX_IO_URING_H
#error "vsr-io.h must not include the io_uring UAPI"
#endif

#if __has_include(<linux/io_uring.h>)
#include <linux/io_uring.h>

_Static_assert(_Generic(((struct vsr_io_ring_options *)0)->sqes,
                   struct io_uring_sqe *: 1,
                   default: 0),
               "options use the system's SQE tag");
#endif
