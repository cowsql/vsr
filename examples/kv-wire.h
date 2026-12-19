#ifndef KV_WIRE_H
#define KV_WIRE_H

#include "kv-app.h"
#include "vsr.h"

#include <netinet/in.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * The bytes between a client and a server. The library has no say in them: it
 * never sees a client.
 *
 * Both directions carry frames: a 32-bit length, then that many bytes. All
 * integers are little-endian.
 *
 *   hello    server to client, once, when it takes the connection
 *            u64 node
 *   request  client to server, one at a time
 *            u64 client.hi, u64 client.lo, u64 number, u64 epoch, command
 *   reply    server to client, one for each request
 *            u64 client.hi, u64 client.lo, u64 number, u64 op, u64 view,
 *            u64 primary, u64 epoch, u32 status, u32 flags, u32 code, result
 *
 * A reply names the primary by its replica number, which is also its node. The
 * hello tells the client which address that is.
 */

#define KV_LENGTH_BYTES 4u
#define KV_HELLO_BYTES 8u
#define KV_REQUEST_HEADER_BYTES 32u
#define KV_REPLY_HEADER_BYTES 68u

#define KV_HELLO_FRAME (KV_LENGTH_BYTES + KV_HELLO_BYTES)
#define KV_REQUEST_FRAME                                                       \
    (KV_LENGTH_BYTES + KV_REQUEST_HEADER_BYTES + KV_COMMAND_BYTES)
#define KV_REPLY_FRAME                                                         \
    (KV_LENGTH_BYTES + KV_REPLY_HEADER_BYTES + KV_RESULT_BYTES)

struct kv_request {
    struct vsr_request_id id;
    uint64_t epoch;
    const char *command;
    size_t command_size;
};

/* Each writes one frame and returns its size. The frame must have room for the
 * greatest of its kind. */
size_t kv_write_hello(uint8_t *frame, uint64_t node);
size_t kv_write_request(uint8_t *frame, const struct kv_request *request);
size_t kv_write_reply(uint8_t *frame, const struct vsr_reply *reply);

enum kv_frame {
    KV_FRAME_PARTIAL, /* More bytes have to come. */
    KV_FRAME_WHOLE,
    KV_FRAME_BROKEN /* No such frame: the connection is of no more use. */
};

/* Each reads the one frame that the bytes hold or begin. What it returns points
 * into them. */
enum kv_frame kv_read_hello(const uint8_t *bytes, size_t size, uint64_t *node);
enum kv_frame kv_read_request(const uint8_t *bytes, size_t size,
                              struct kv_request *request);
/* The result has one span, which is *span. The membership is NULL: the group is
 * fixed, so a reply carries its epoch alone. */
enum kv_frame kv_read_reply(const uint8_t *bytes, size_t size,
                            struct vsr_reply *reply, struct vsr_span *span,
                            uint64_t *epoch);

/* "A.B.C.D:PORT", with a port that isn't 0. */
bool kv_read_address(const char *text, struct sockaddr_in *address);

#endif /* KV_WIRE_H */
