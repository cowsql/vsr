#ifndef KV_H
#define KV_H

#include "vsr.h"

#include <netinet/in.h>
#include <stdint.h>

/*
 * A replicated key-value service using vsr over its own ring. See README.md
 * for what it does and how to run it.
 *
 *   kv.c              the commands and their arguments
 *   kv-app.c          the replicated application: a map from keys to lists
 *   kv-server.c       `kv serve` and `kv recover`: the engine and replica loop
 *   kv-connections.c  the server's client connections
 *   kv-ring.c         the server's Linux ring driver
 *   kv-client.c       `kv client`: lines from stdin, answers to stdout
 *   kv-wire.c         the bytes between a client and a server
 */

#define KV_NODES 3u

/* Exit statuses. */
enum kv_status {
    KV_DONE = 0,
    KV_FAILED = 1,
    KV_USAGE = 2,
    KV_NO_RING = 77 /* This machine can't make a ring. */
};

struct kv_server_options {
    uint32_t node; /* 1 to KV_NODES; it hosts the replica of that number. */
    const char *directory;
    enum vsr_start_mode start_mode;
    enum vsr_durability durability;
    struct sockaddr_in clients; /* Where this node listens for clients. */
    struct sockaddr_in peers[KV_NODES]; /* Every node's, its own included. */
};

/* Both run until they are done and return an exit status. */
int kv_serve(const struct kv_server_options *options);
int kv_client(const struct sockaddr_in servers[KV_NODES]);

/* A line of a server's log, on stderr. */
__attribute__((format(printf, 1, 2))) void kv_log(const char *format, ...);

#endif /* KV_H */
