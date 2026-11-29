#include "../metal-runtime/bs_metal_server.h"
#include "../sr-runtime/bs_sr.h"
#include "../wlan-runtime/bs_wlan.h"
#include "../../include/bambuscan_protocol.h"
#include "../../include/bambuscan_unix_ipc.h"

#import <Foundation/Foundation.h>
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <atomic>
#include <memory>

static volatile sig_atomic_t g_running = 1;
static int g_listen_fd = -1;
static std::atomic<uint64_t> g_next_client_id{1};

static void on_signal(int sig) {
    (void)sig;
    g_running = 0;
    int fd = g_listen_fd;
    g_listen_fd = -1;
    if (fd >= 0) {
        shutdown(fd, SHUT_RDWR);
        close(fd);
    }
}

typedef struct ClientArgs {
    std::shared_ptr<BsMetalContext> metal_ctx;
    int                            fd;
    uint64_t                       client_id;
} ClientArgs;

static void *client_thread(void *arg) {
    ClientArgs *ca = (ClientArgs *)arg;
    auto metal_ctx = std::move(ca->metal_ctx);
    int fd = ca->fd;
    uint64_t client_id = ca->client_id;
    delete ca;

    while (g_running) {
        BsMsgHeader hdr;
        if (bs_ipc_read_exact(fd, &hdr, sizeof(hdr)) != 0) {
            break;
        }
        if (hdr.magic != BAMBUSCAN_PROTOCOL_MAGIC ||
            hdr.version != BAMBUSCAN_PROTOCOL_VERSION) {
            break;
        }
        if (hdr.payload_size > 256u * 1024u * 1024u) {
            break;
        }

        uint8_t *payload = nullptr;
        if (hdr.payload_size > 0) {
            payload = (uint8_t *)malloc(hdr.payload_size);
            if (!payload || bs_ipc_read_exact(fd, payload, hdr.payload_size) != 0) {
                free(payload);
                break;
            }
        }

        BsMsgHeader out_hdr;
        memset(&out_hdr, 0, sizeof(out_hdr));
        out_hdr.magic      = BAMBUSCAN_PROTOCOL_MAGIC;
        out_hdr.version    = BAMBUSCAN_PROTOCOL_VERSION;
        out_hdr.cmd        = hdr.cmd;
        out_hdr.status     = BS_ERR_NOT_SUPPORTED;
        out_hdr.request_id = hdr.request_id;

        uint8_t *out_payload = nullptr;
        int out_fd = -1;
        bool use_wlan_free = false;

        if (hdr.cmd == BS_CMD_PING) {
            out_hdr.status = BS_OK;
        } else if (hdr.cmd < 70u) {
            bs_metal_handle_request_for_client(
                metal_ctx.get(),
                client_id,
                &hdr,
                payload,
                hdr.payload_size,
                &out_hdr,
                &out_payload,
                &out_fd
            );
        } else if (hdr.cmd >= 70u && hdr.cmd < 80u) {
            uint32_t status = BS_ERR_NOT_SUPPORTED;
            void *resp = nullptr;
            uint32_t resp_len = 0;
            bs_sr_handle_request_for_client(client_id, hdr.cmd, payload, hdr.payload_size, &status, &resp, &resp_len);
            out_hdr.status = status;
            out_hdr.payload_size = resp_len;
            out_payload = (uint8_t *)resp;
        } else if (hdr.cmd >= 80u && hdr.cmd < 90u) {
            uint32_t status = BS_ERR_NOT_SUPPORTED;
            void *resp = nullptr;
            uint32_t resp_len = 0;
            bs_wlan_handle_request(hdr.cmd, payload, hdr.payload_size, &status, &resp, &resp_len);
            out_hdr.status = status;
            out_hdr.payload_size = resp_len;
            out_payload = (uint8_t *)resp;
            use_wlan_free = true;
        }

        free(payload);

        int rc = bs_metal_send_response(fd, &out_hdr, out_payload, out_fd);
        if (use_wlan_free) {
            bs_wlan_free(out_payload);
        } else {
            free(out_payload);
        }
        if (out_fd >= 0) {
            close(out_fd);
        }
        if (rc != 0) {
            break;
        }
    }

    bs_metal_client_disconnect(metal_ctx.get(), client_id);
    bs_sr_client_disconnect(client_id);
    close(fd);
    return nullptr;
}

int main(int argc, char **argv) {
    char sock_path[1024];
    bs_ipc_default_sock_path(sock_path, sizeof(sock_path));

    const char *cache_dir_arg = nullptr;
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--socket") == 0 && i + 1 < argc) {
            snprintf(sock_path, sizeof(sock_path), "%s", argv[++i]);
        } else if (strcmp(argv[i], "--cache-dir") == 0 && i + 1 < argc) {
            cache_dir_arg = argv[++i];
        }
    }

    setenv("BAMBUSCAN_ENGINE_SOCK", sock_path, 1);
    if (cache_dir_arg && cache_dir_arg[0]) {
        setenv("BAMBUSCAN_METAL_CACHE", cache_dir_arg, 1);
    }

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    /* No SA_RESTART so SIGINT/SIGTERM wakes accept(). */
    sa.sa_flags = 0;

    signal(SIGPIPE, SIG_IGN);
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGTERM, &sa, nullptr);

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
    if (strlen(sock_path) >= sizeof(addr.sun_path)) {
        fprintf(stderr, "bambuscan-engine: socket path too long: %s\n", sock_path);
        close(srv);
        return 1;
    }
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sock_path);

    if (bind(srv, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        perror("bind");
        close(srv);
        return 1;
    }
    chmod(sock_path, 0600);
    if (listen(srv, 32) != 0) {
        perror("listen");
        close(srv);
        unlink(sock_path);
        return 1;
    }
    g_listen_fd = srv;

    std::shared_ptr<BsMetalContext> metal_ctx(bs_metal_context_create(), bs_metal_context_destroy);
    if (!metal_ctx) {
        fprintf(stderr, "bambuscan-engine: failed to create Metal context\n");
        close(srv);
        unlink(sock_path);
        return 1;
    }

    fprintf(stderr, "bambuscan-engine (arm64) listening on %s\n", sock_path);
    fflush(stderr);

    while (g_running) {
        int cfd = accept(srv, nullptr, nullptr);
        if (cfd < 0) {
            if (errno == EINTR && g_running) {
                continue;
            }
            break;
        }
        uint64_t cid = g_next_client_id.fetch_add(1, std::memory_order_relaxed);
        ClientArgs *ca = new (std::nothrow) ClientArgs{metal_ctx, cfd, cid};
        if (!ca) {
            close(cfd);
            continue;
        }
        pthread_t th;
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        if (pthread_create(&th, &attr, client_thread, ca) != 0) {
            close(cfd);
            delete ca;
        }
        pthread_attr_destroy(&attr);
    }

    if (g_listen_fd >= 0) {
        close(g_listen_fd);
        g_listen_fd = -1;
    }
    unlink(sock_path);
    return 0;
}
