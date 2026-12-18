#include "config.h"

#include "kv-wire.h"

#include <arpa/inet.h>
#include <string.h>

/* -------------------------------------------------------------------------
 * Fields
 * ---------------------------------------------------------------------- */

static void put32(uint8_t **out, uint32_t value)
{
    for (uint32_t i = 0; i < 4; ++i) {
        *(*out)++ = (uint8_t)(value >> (8 * i));
    }
}

static void put64(uint8_t **out, uint64_t value)
{
    put32(out, (uint32_t)(value & UINT32_MAX));
    put32(out, (uint32_t)(value >> 32));
}

static uint32_t get32(const uint8_t **in)
{
    uint32_t value = 0;

    for (uint32_t i = 0; i < 4; ++i) {
        value |= (uint32_t)(*(*in)++) << (8 * i);
    }
    return value;
}

static uint64_t get64(const uint8_t **in)
{
    uint64_t low = get32(in);

    return low | (uint64_t)get32(in) << 32;
}

static void put_id(uint8_t **out, const struct vsr_request_id *id)
{
    put64(out, id->client.hi);
    put64(out, id->client.lo);
    put64(out, id->number);
}

static struct vsr_request_id get_id(const uint8_t **in)
{
    struct vsr_request_id id;

    id.client.hi = get64(in);
    id.client.lo = get64(in);
    id.number = get64(in);
    return id;
}

/* -------------------------------------------------------------------------
 * Frames
 * ---------------------------------------------------------------------- */

/* Moves *in past the length of a frame with `least` to `most` bytes after it,
 * and sets *left to what it says. */
static enum kv_frame get_length(const uint8_t **in, size_t size, size_t least,
                                size_t most, size_t *left)
{
    if (size < KV_LENGTH_BYTES) {
        return KV_FRAME_PARTIAL;
    }
    *left = get32(in);
    if (*left < least || *left > most || size - KV_LENGTH_BYTES > *left) {
        /* The last: two frames, where each side waits for the other's. */
        return KV_FRAME_BROKEN;
    }
    return size - KV_LENGTH_BYTES < *left ? KV_FRAME_PARTIAL : KV_FRAME_WHOLE;
}

size_t kv_write_hello(uint8_t *frame, uint64_t node)
{
    uint8_t *out = frame;

    put32(&out, KV_HELLO_BYTES);
    put64(&out, node);
    return KV_HELLO_FRAME;
}

enum kv_frame kv_read_hello(const uint8_t *bytes, size_t size, uint64_t *node)
{
    const uint8_t *in = bytes;
    size_t left;
    enum kv_frame frame =
        get_length(&in, size, KV_HELLO_BYTES, KV_HELLO_BYTES, &left);

    if (frame == KV_FRAME_WHOLE) {
        *node = get64(&in);
    }
    return frame;
}

size_t kv_write_request(uint8_t *frame, const struct kv_request *request)
{
    uint8_t *out = frame;

    put32(&out, (uint32_t)(KV_REQUEST_HEADER_BYTES + request->command_size));
    put_id(&out, &request->id);
    put64(&out, request->epoch);
    if (request->command_size > 0) {
        memcpy(out, request->command, request->command_size);
        out += request->command_size;
    }
    return (size_t)(out - frame);
}

enum kv_frame kv_read_request(const uint8_t *bytes, size_t size,
                              struct kv_request *request)
{
    const uint8_t *in = bytes;
    size_t left;
    enum kv_frame frame =
        get_length(&in, size, KV_REQUEST_HEADER_BYTES,
                   KV_REQUEST_HEADER_BYTES + KV_COMMAND_BYTES, &left);

    if (frame == KV_FRAME_WHOLE) {
        request->id = get_id(&in);
        request->epoch = get64(&in);
        request->command = (const char *)in;
        request->command_size = left - KV_REQUEST_HEADER_BYTES;
    }
    return frame;
}

size_t kv_write_reply(uint8_t *frame, const struct vsr_reply *reply)
{
    uint8_t *out = frame;

    put32(&out, (uint32_t)(KV_REPLY_HEADER_BYTES + reply->result.data.size));
    put_id(&out, &reply->request);
    put64(&out, reply->op);
    put64(&out, reply->view);
    put64(&out, reply->primary);
    put64(&out, reply->membership->epoch);
    put32(&out, reply->status);
    put32(&out, reply->flags);
    put32(&out, (uint32_t)reply->result.code);
    for (uint32_t i = 0; i < reply->result.data.count; ++i) {
        const struct vsr_span *span = &reply->result.data.spans[i];

        memcpy(out, span->data, span->size);
        out += span->size;
    }
    return (size_t)(out - frame);
}

enum kv_frame kv_read_reply(const uint8_t *bytes, size_t size,
                            struct vsr_reply *reply, struct vsr_span *span,
                            uint64_t *epoch)
{
    const uint8_t *in = bytes;
    size_t left;
    enum kv_frame frame =
        get_length(&in, size, KV_REPLY_HEADER_BYTES,
                   KV_REPLY_HEADER_BYTES + KV_RESULT_BYTES, &left);

    if (frame != KV_FRAME_WHOLE) {
        return frame;
    }
    memset(reply, 0, sizeof(*reply));
    reply->request = get_id(&in);
    reply->op = get64(&in);
    reply->view = get64(&in);
    reply->primary = get64(&in);
    *epoch = get64(&in);
    reply->status = get32(&in);
    reply->flags = get32(&in);
    reply->result.code = (int32_t)get32(&in);
    span->data = in;
    span->size = left - KV_REPLY_HEADER_BYTES;
    if (span->size > 0) {
        reply->result.data.spans = span;
        reply->result.data.count = 1;
        reply->result.data.size = span->size;
    }
    return KV_FRAME_WHOLE;
}

/* -------------------------------------------------------------------------
 * Addresses
 * ---------------------------------------------------------------------- */

bool kv_read_address(const char *text, struct sockaddr_in *address)
{
    const char *colon = strchr(text, ':');
    char host[INET_ADDRSTRLEN];
    uint32_t port = 0;

    if (colon == NULL || (size_t)(colon - text) >= sizeof(host)) {
        return false;
    }
    memcpy(host, text, (size_t)(colon - text));
    host[colon - text] = '\0';
    for (const char *c = colon + 1; *c != '\0'; ++c) {
        if (*c < '0' || *c > '9' || port > UINT16_MAX) {
            return false;
        }
        port = port * 10 + (uint32_t)(*c - '0');
    }
    memset(address, 0, sizeof(*address));
    address->sin_family = AF_INET;
    address->sin_port = htons((uint16_t)port);
    return port != 0 && port <= UINT16_MAX &&
           inet_pton(AF_INET, host, &address->sin_addr) == 1;
}
