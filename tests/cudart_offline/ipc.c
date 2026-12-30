// Adapted from bridge/ipc_writev_test.c in Bambu-Scan-for-Mac v1.2.0
// by TommyZihao and contributors. See packaging/S1_HELPER_NOTICE.txt.
#include <errno.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

// Limit individual client writes or inject an errno. A trailing zero ends
// the script and subsequent writes go directly to the socket.
static _Thread_local const int *write_steps;

static ssize_t client_write(int fd, const void *bytes, size_t length) {
    if (write_steps) {
        int step = *write_steps++;
        if (!*write_steps) write_steps = NULL;
        if (step < 0) {
            errno = -step;
            return -1;
        }
        if ((size_t)step < length) length = (size_t)step;
    }
    return write(fd, bytes, length);
}

#define write client_write
#include "test.h"
#undef write

static const BsStreamOpReq request = { .stream_id = UINT64_C(0x0102030405060708) };
static const BsMsgHeader header = {
    .magic = BAMBUSCAN_PROTOCOL_MAGIC,
    .version = BAMBUSCAN_PROTOCOL_VERSION,
    .cmd = BS_CMD_STREAM_SYNC,
    .request_id = 42,
    .payload_size = sizeof request
};

static void expect_request(int fd, const BsMsgHeader *expected, size_t payload_size) {
    BsMsgHeader observed;
    CHECK(bs_ipc_read_exact(fd, &observed, sizeof observed) == 0);
    CHECK(memcmp(&observed, expected, sizeof observed) == 0);
    if (payload_size) {
        BsStreamOpReq payload;
        CHECK(payload_size <= sizeof payload);
        CHECK(bs_ipc_read_exact(fd, &payload, payload_size) == 0);
        CHECK(memcmp(&payload, &request, payload_size) == 0);
    }
}

static void check_frame(BsMsgHeader expected) {
    int pair[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
    BsIpcClient client = { PTHREAD_MUTEX_INITIALIZER, pair[0], 41, 0 };
    BsMsgHeader reply = expected;
    reply.payload_size = 0;
    CHECK(write(pair[1], &reply, sizeof reply) == sizeof reply);

    uint32_t status;
    const void *payload = expected.payload_size ? &request : NULL;
    CHECK(bs_ipc_call(&client, expected.cmd, payload, expected.payload_size,
                      &status, NULL, NULL, NULL) == 0);
    CHECK(!write_steps && status == BS_OK);
    CHECK(close(client.fd) == 0);
    expect_request(pair[1], &expected, expected.payload_size);
    expect_eof(pair[1]);
    CHECK(pthread_mutex_destroy(&client.lock) == 0);
}

static void check_framing(void) {
    check_frame(header);
    for (int cut = 1; cut < (int)sizeof header; ++cut) {
        write_steps = (const int[]){cut, 0};
        check_frame(header);
    }
    for (int cut = 1; cut < (int)sizeof request; ++cut) {
        write_steps = (const int[]){sizeof header, cut, 0};
        check_frame(header);
    }
    write_steps = (const int[]){-EINTR, 5, -EINTR, 3, sizeof header - 8, -EINTR, 2, 0};
    check_frame(header);

    BsMsgHeader device = header;
    device.cmd = BS_CMD_DEVICE_SYNC;
    device.payload_size = 0;
    write_steps = (const int[]){-EINTR, 4, 0};
    check_frame(device);
    puts("PASS IPC framing, short writes, EINTR and header-only requests");
}

static const uint64_t reply_body = UINT64_C(0x3141592653589793);
static uint8_t batch[(128 << 10) + 17];

static void send_descriptor(int fd) {
    int channel[2];
    CHECK(pipe(channel) == 0);
    CHECK(write(channel[1], "x", 1) == 1);
    CHECK(close(channel[1]) == 0);

    BsMsgHeader reply = header;
    reply.payload_size = sizeof reply_body;
    struct iovec part = { &reply, sizeof reply };
    union {
        struct cmsghdr align;
        unsigned char bytes[CMSG_SPACE(sizeof(int))];
    } control = {0};
    struct msghdr message = {
        .msg_iov = &part,
        .msg_iovlen = 1,
        .msg_control = control.bytes,
        .msg_controllen = sizeof control.bytes
    };
    struct cmsghdr *cm = CMSG_FIRSTHDR(&message);
    CHECK(cm != NULL);
    cm->cmsg_level = SOL_SOCKET;
    cm->cmsg_type = SCM_RIGHTS;
    cm->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(cm), &channel[0], sizeof(int));
    CHECK(sendmsg(fd, &message, 0) == sizeof reply);
    CHECK(close(channel[0]) == 0);
    CHECK(bs_ipc_write_full(fd, &reply_body, sizeof reply_body) == 0);
}

static void *serve_retry(void *unused) {
    (void)unused;
    int fd = accept(listener, NULL, NULL);
    CHECK(fd >= 0);
    expect_request(fd, &header, sizeof request);
    send_descriptor(fd);

    BsMsgHeader next;
    CHECK(bs_ipc_read_exact(fd, &next, sizeof next) == 0);
    CHECK(next.cmd == BS_CMD_LAUNCH_BATCH && next.request_id == 43);
    CHECK(next.payload_size == sizeof batch);
    uint8_t piece[701];
    for (size_t offset = 0; offset < sizeof batch;) {
        size_t length = sizeof batch - offset;
        if (length > sizeof piece) length = sizeof piece;
        CHECK(bs_ipc_read_exact(fd, piece, length) == 0);
        CHECK(memcmp(piece, batch + offset, length) == 0);
        offset += length;
    }
    next.status = BS_ERR_INVALID_ARGUMENT;
    next.payload_size = 0;
    CHECK(bs_ipc_write_full(fd, &next, sizeof next) == 0);
    expect_eof(fd);
    return NULL;
}

static void check_reconnect(void) {
    for (size_t i = 0; i < sizeof batch; ++i) batch[i] = (uint8_t)(i * 23);
    int pair[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
    BsIpcClient client = { PTHREAD_MUTEX_INITIALIZER, pair[0], 41, 0 };
    pthread_t server;
    CHECK(pthread_create(&server, NULL, serve_retry, NULL) == 0);

    write_steps = (const int[]){sizeof header, 3, -EPIPE, -EINTR, 0};
    uint32_t status, length;
    void *body;
    int received;
    CHECK(bs_ipc_call(&client, header.cmd, &request, sizeof request,
                      &status, &body, &length, &received) == 0);
    CHECK(!write_steps && client.next_req_id == 42);
    CHECK(client.generation == 1);
    CHECK(status == BS_OK && length == sizeof reply_body);
    CHECK(body && memcmp(body, &reply_body, length) == 0);
    free(body);
    char byte;
    CHECK(received >= 0 && read(received, &byte, 1) == 1 && byte == 'x');
    CHECK(close(received) == 0);
    expect_request(pair[1], &header, 3);
    expect_eof(pair[1]);

    CHECK(bs_ipc_call(&client, BS_CMD_LAUNCH_BATCH, batch, sizeof batch,
                      &status, NULL, NULL, NULL) == 0);
    CHECK(status == BS_ERR_INVALID_ARGUMENT && client.next_req_id == 43);
    CHECK(close(client.fd) == 0);
    CHECK(pthread_join(server, NULL) == 0);
    CHECK(pthread_mutex_destroy(&client.lock) == 0);
    puts("PASS IPC partial disconnect, same-ID retry, SCM_RIGHTS and large payload");
}

static void check_retry_limit(void) {
    int pair[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
    BsIpcClient client = { PTHREAD_MUTEX_INITIALIZER, pair[0], 41, 0 };
    uint32_t status, length;
    void *body;
    int received;
    write_steps = (const int[]){-EPIPE, -EPIPE, 0};
    CHECK(bs_ipc_call(&client, header.cmd, &request, sizeof request,
                      &status, &body, &length, &received) == -1);
    CHECK(!write_steps && client.next_req_id == 42 && client.fd == -1);
    CHECK(status == BS_ERR_IO && body == NULL && length == 0 && received == -1);
    expect_eof(pair[1]);
    int retry = accept(listener, NULL, NULL);
    CHECK(retry >= 0);
    expect_eof(retry);

    // A fully sent request may have executed even when its reply is lost.
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
    client.fd = pair[0];
    CHECK(shutdown(pair[1], SHUT_WR) == 0);
    CHECK(bs_ipc_call(&client, header.cmd, &request, sizeof request,
                      &status, NULL, NULL, NULL) == -1);
    CHECK(client.next_req_id == 43 && client.fd == -1 && status == BS_ERR_IO);
    BsMsgHeader last = header;
    last.request_id = 43;
    expect_request(pair[1], &last, sizeof request);
    expect_eof(pair[1]);
    CHECK(pthread_mutex_destroy(&client.lock) == 0);
    puts("PASS IPC single retry limit and no replay after response EOF");
}

int main(void) {
    start_listener();
    check_framing();
    check_reconnect();
    check_retry_limit();
    stop_listener();
    return 0;
}
