#include "bs_metal_server.h"
#include "../../include/bambuscan_unix_ipc.h"

#import <Foundation/Foundation.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <atomic>
#include <memory>

static volatile sig_atomic_t g_running = 1;
static std::atomic<uint64_t> g_next_client_id{1};
static void on_sig(int) { g_running = 0; }

struct ClientArgs {
    std::shared_ptr<BsMetalContext> ctx;
    int                            fd;
    uint64_t                       client_id;
};

static void *client_thread(void *arg) {
    ClientArgs *ca = (ClientArgs *)arg;
    auto ctx = std::move(ca->ctx);
    int fd = ca->fd;
    uint64_t client_id = ca->client_id;
    delete ca;

    while (g_running) {
        BsMsgHeader hdr;
        if (bs_ipc_read_exact(fd, &hdr, sizeof(hdr)) != 0) break;
        if (hdr.magic != BAMBUSCAN_PROTOCOL_MAGIC) break;
        uint8_t *payload = nullptr;
        if (hdr.payload_size > 0) {
            payload = (uint8_t *)malloc(hdr.payload_size);
            if (!payload || bs_ipc_read_exact(fd, payload, hdr.payload_size) != 0) {
                free(payload);
                break;
            }
        }
        BsMsgHeader out_hdr;
        uint8_t *out_payload = nullptr;
        int out_fd = -1;
        bs_metal_handle_request_for_client(ctx.get(), client_id, &hdr, payload, hdr.payload_size, &out_hdr, &out_payload, &out_fd);
        free(payload);

        int rc = bs_metal_send_response(fd, &out_hdr, out_payload, out_fd);
        free(out_payload);
        if (out_fd >= 0) close(out_fd);
        if (rc != 0) break;
    }

    bs_metal_client_disconnect(ctx.get(), client_id);
    close(fd);
    return nullptr;
}

int main(int argc, char **argv) {
    signal(SIGPIPE, SIG_IGN);
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_sig;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0; /* Clear SA_RESTART so SIGINT/SIGTERM interrupts accept() */
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGTERM, &sa, nullptr);

    char sock_path[1024];
    bs_ipc_default_sock_path(sock_path, sizeof(sock_path));
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--socket") == 0 && i + 1 < argc) {
            snprintf(sock_path, sizeof(sock_path), "%s", argv[++i]);
        }
    }

    bs_ipc_ensure_parent_dir(sock_path);
    unlink(sock_path);

    int srv = socket(AF_UNIX, SOCK_STREAM, 0);
    if (srv < 0) {
        perror("socket");
        return 1;
    }
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sock_path);
    if (bind(srv, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        perror("bind");
        close(srv);
        return 1;
    }
    if (listen(srv, 16) != 0) {
        perror("listen");
        close(srv);
        return 1;
    }

    std::shared_ptr<BsMetalContext> ctx(bs_metal_context_create(), bs_metal_context_destroy);
    if (!ctx) {
        fprintf(stderr, "Failed to create Metal context\n");
        close(srv);
        return 1;
    }
    fprintf(stderr, "bambuscan-engine-metal listening on %s\n", sock_path);

    while (g_running) {
        int cfd = accept(srv, nullptr, nullptr);
        if (cfd < 0) {
            if (errno == EINTR) continue;
            break;
        }
        uint64_t cid = g_next_client_id.fetch_add(1, std::memory_order_relaxed);
        ClientArgs *ca = new (std::nothrow) ClientArgs{ctx, cfd, cid};
        if (!ca) {
            close(cfd);
            continue;
        }
        pthread_t th;
        if (pthread_create(&th, nullptr, client_thread, ca) == 0) {
            pthread_detach(th);
        } else {
            close(cfd);
            delete ca;
        }
    }

    close(srv);
    unlink(sock_path);
    return 0;
}
