#ifndef VSR_IO_ERRORS_H
#define VSR_IO_ERRORS_H

#include <errno.h>
#include <stdint.h>

/*
 * The engine's errno classes (decisions/errno-classes): what an errno does to
 * the engine as a whole. It includes nothing of the engine, so that an
 * executor may use it too.
 *
 * EAGAIN is EWOULDBLOCK and EOPNOTSUPP is ENOTSUP on Linux: each is named
 * once. ECANCELED is no failure: a record's owner handles it before it
 * classifies.
 */

enum vsr_io_errno_class {
    VSR_IO_ERRNO_SHORTAGE,    /* retried after the engine's backoff */
    VSR_IO_ERRNO_ENVIRONMENT, /* retried, shown in vsr_io_stats.waiting */
    VSR_IO_ERRNO_PROGRAMMING  /* stops the engine */
};

/* result: a negative errno. An errno in no list is ENVIRONMENT. */
static inline enum vsr_io_errno_class vsr_io_errno_class(int32_t result)
{
    switch (result) {
    case -ENOMEM:
    case -ENOBUFS:
    case -EAGAIN:
    case -EBUSY:
    case -EINTR:
    case -EMFILE:
    case -ENFILE:
        return VSR_IO_ERRNO_SHORTAGE;
    case -EINVAL:
    case -EBADF:
    case -EBADFD:
    case -EFAULT:
    case -ENOTSOCK:
    case -EOPNOTSUPP:
    case -ENOSYS:
    case -EAFNOSUPPORT:
    case -EPROTONOSUPPORT:
    case -ESOCKTNOSUPPORT:
    case -EPROTOTYPE:
    case -EDESTADDRREQ:
    case -EISCONN:
    case -EEXIST:
    case -ENXIO:
    case -ENAMETOOLONG:
    case -E2BIG:
    case -EOVERFLOW:
    case -ERANGE:
        return VSR_IO_ERRNO_PROGRAMMING;
    default:
        /* The environment list (EADDRINUSE, EACCES, EIO, ECONNREFUSED...)
         * and every errno in no list. */
        return VSR_IO_ERRNO_ENVIRONMENT;
    }
}

#endif /* VSR_IO_ERRORS_H */
