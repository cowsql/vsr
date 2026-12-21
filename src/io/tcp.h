#ifndef VSR_IO_TCP_H
#define VSR_IO_TCP_H

#include <netinet/tcp.h>

/* Linux v6.18, include/uapi/linux/tcp.h. Older libc headers omit it. */
#ifndef TCP_RTO_MAX_MS
#define TCP_RTO_MAX_MS 44
#endif

#endif
