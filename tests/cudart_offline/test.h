// Adapted from Bambu-Scan-for-Mac v1.2.0 by TommyZihao and contributors.
// See packaging/S1_HELPER_NOTICE.txt.
#ifndef CUDART_OFFLINE_TEST_H
#define CUDART_OFFLINE_TEST_H

#include "bambuscan_unix_ipc.h"

#define CHECK(expr) do { \
    if (!(expr)) { \
        fprintf(stderr, "%s:%d: %s failed\n", __FILE__, __LINE__, #expr); \
        exit(EXIT_FAILURE); \
    } \
} while (0)

static const struct sockaddr_un address = {
    .sun_family = AF_UNIX,
    .sun_path = "./engine.sock"
};
static int listener;

static void start_listener(void) {
    alarm(35);
    CHECK(setenv("BAMBUSCAN_ENGINE_SOCK", address.sun_path, 1) == 0);
    CHECK(setenv("BAMBUSCAN_REQUIRE_PRECOMPILED", "1", 1) == 0);
    CHECK(unsetenv("BAMBUSCAN_ENGINE_BIN") == 0);
    listener = socket(AF_UNIX, SOCK_STREAM, 0);
    CHECK(listener >= 0);
    CHECK(bind(listener, (const struct sockaddr *)&address, sizeof address) == 0);
    CHECK(listen(listener, 2) == 0);
}

static void stop_listener(void) {
    CHECK(close(listener) == 0);
    CHECK(unlink(address.sun_path) == 0);
}

static void expect_eof(int fd) {
    char extra;
    CHECK(read(fd, &extra, 1) == 0);
    CHECK(close(fd) == 0);
}

#endif
